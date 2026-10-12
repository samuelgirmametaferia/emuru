// Emuru system shell: freestanding, persistent, ring-3 userspace.
#include <stdint.h>
#include <stddef.h>

#define SYSCALL_EXIT 0
#define SYSCALL_CONSOLE_WRITE 1
#define SYSCALL_DISPLAY_SUBMIT 2
#define SYSCALL_INPUT_READ 3
#define SYSCALL_ARK_REQUEST 4
#define SYSCALL_PROCESS_CONTROL 5
#define SYSCALL_PIPE_IO 6
#define SYSCALL_FILE_IO 7
#define SYSCALL_CAPABILITY_CLOSE 8
#define SYSCALL_SURFACE_CONTROL 9
#define SYSCALL_TRACE_CONTROL 11

#define CONSOLE_OP 1
#define DISPLAY_OP 1
#define INPUT_OP 1
#define INPUT_EVENT_OP 2
#define ARK_OP 1
#define TRACE_SNAPSHOT_OP 1
#define TRACE_MARK_BEGIN_OP 2
#define TRACE_MARK_END_OP 3
#define TRACE_CPU_COUNT_OP 4
#define TRACE_READ_RIGHT (1u << 1)
#define TRACE_MARK_RIGHT (1u << 2)
#define PROCESS_SPAWN_OP 1
#define PROCESS_WAIT_OP 2
#define PROCESS_REAP_OP 3
#define PROCESS_SPAWN_RIGHT (1u << 0)
#define PROCESS_WAIT_RIGHT (1u << 1)
#define SPAWN_FLAG_CONSOLE (1u << 0)
#define SPAWN_FLAG_STDIN_PIPE (1u << 1)
#define SPAWN_FLAG_GPU_SURFACE (1u << 2)
#define SPAWN_FLAG_FILESYSTEM_READ (1u << 3)
#define SPAWN_FLAG_INPUT (1u << 4)
#define PIPE_READ_OP 1
#define PIPE_READ_RIGHT (1u << 0)
#define FS_OPEN_OP 1
#define FS_READ_OP 2
#define FS_WRITE_OP 3
#define FS_LIST_OP 4
#define FS_MKDIR_OP 5
#define FS_IS_DIRECTORY_OP 6
#define ROOT_OPEN_RIGHT (1u << 0)
#define ROOT_LIST_RIGHT (1u << 1)
#define ROOT_CREATE_RIGHT (1u << 2)
#define FILE_READ_RIGHT (1u << 0)
#define FILE_WRITE_RIGHT (1u << 1)
#define OPEN_READ (1u << 0)
#define OPEN_WRITE (1u << 1)
#define OPEN_CREATE (1u << 2)
#define OPEN_TRUNCATE (1u << 3)
#define RIGHT_0 1
#define SURFACE_CREATE_OP 1
#define SURFACE_ACQUIRE_OP 2
#define SURFACE_PRESENT_OP 3
#define SURFACE_RELEASE_OP 4
#define SURFACE_CONFIGURE_OP 5
#define SURFACE_CREATE_RIGHTS ((1u << 1) | (1u << 2) | (1u << 3))
#define SURFACE_ACQUIRE_RIGHT (1u << 0)
#define SURFACE_PRESENT_RIGHT (1u << 1)
#define SURFACE_CONFIGURE_RIGHT (1u << 2)
#define SURFACE_FLAG_VISIBLE (1u << 0)
#define SURFACE_FLAG_OPAQUE (1u << 1)
#define SURFACE_FLAG_FOCUSABLE (1u << 2)
#define SURFACE_FLAG_REQUEST_FOCUS (1u << 3)
#define SURFACE_STATE_VISIBLE (1u << 0)
#define SURFACE_STATE_FOCUSED (1u << 1)
#define SURFACE_STATE_FULLY_OCCLUDED (1u << 2)
#define GPU_TELEMETRY_OPERATION 6
#define GPU_RIGHT_ADAPTER_QUERY (1u << 0)

#define DISPLAY_MAGIC 0x49554d45u
#define DISPLAY_VERSION 1
#define OP_CLEAR 1
#define OP_FILL 2
#define OP_GRADIENT 3
#define OP_ROUNDED 4
#define OP_STROKE 5
#define OP_TEXT 6
#define TEXT_TRANSPARENT 1

#define C_BG 0x080b10
#define C_BAR 0x10151d
#define C_TERMINAL 0x0b0f14
#define C_LINE 0x263241
#define C_TEXT 0xdce3ea
#define C_MUTED 0x7c8794
#define C_BLUE 0x7dcfff
#define C_CYAN 0x5ccfe6
#define C_GREEN 0x87d96c
#define C_YELLOW 0xf0c674
#define C_RED 0xff6b6b

#define DISPLAY_BYTES 65536
#define MAX_COMMANDS 1400
#define PAYLOAD_BYTES 32768
#define MAX_LINES 96
#define LINE_BYTES 116
#define COMMAND_BYTES 256
#define HISTORY_COUNT 32
#define MAX_ARGS 24
#define TOKEN_BYTES 512
#define ENV_COUNT 20
#define BASE_CELL_WIDTH 16
#define BASE_CELL_HEIGHT 34
#define MAX_GRID_COLUMNS 192
#define MAX_GRID_ROWS 48
#define DIRTY_CHUNK_CELLS 64
#define WIDGET_WIDTH 72
#define TAB_COUNT 16
#define TAB_TITLE_BYTES 24
#define EDITOR_BYTES 8192
#define STAR_COUNT 28

typedef struct __attribute__((packed)) {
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
} ShellBootstrap;

typedef struct {
    uint16_t version;
    uint16_t record_size;
    uint16_t cpu;
    uint16_t reserved;
    uint64_t after_sequence;
    uint64_t next_sequence;
    uint32_t count;
    uint32_t dropped;
} TraceExportHeader;

typedef struct {
    uint64_t sequence;
    uint64_t tsc;
    uint16_t event;
    uint16_t cpu;
    uint32_t reserved;
    uint64_t value;
} TraceRecord;

typedef struct {
    TraceExportHeader header;
    TraceRecord records[64];
} TraceExportPage;

typedef struct {
    uint16_t version;
    uint16_t flags;
    uint32_t width;
    uint32_t height;
    uint8_t image_count;
    uint8_t format;
    uint8_t reserved[6];
    uint64_t surface_capability;
    uint64_t image_addresses[3];
    uint32_t stride;
    uint32_t image_bytes;
    int32_t x;
    int32_t y;
    int32_t z;
    uint32_t reserved2;
} SurfaceCreateRequest;

typedef struct {
    uint16_t version;
    uint8_t image_index;
    uint8_t reserved;
    uint32_t stride;
    uint64_t address;
    uint64_t bytes;
    uint64_t acquire_id;
    uint64_t completed_sequence;
    uint64_t focus_epoch;
    uint32_t visible_tiles;
    uint32_t occluded_tiles;
    uint32_t state_flags;
    uint32_t reserved2;
} SurfaceAcquireResponse;

typedef struct {
    uint16_t version;
    uint8_t image_index;
    uint8_t reserved;
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
    uint64_t acquire_id;
    uint64_t sequence;
} SurfacePresentRequest;

typedef struct {
    uint16_t version;
    uint8_t image_index;
    uint8_t reserved0;
    uint32_t reserved1;
    uint64_t acquire_id;
} SurfaceReleaseRequest;

typedef struct {
    uint16_t version;
    uint16_t flags;
    int32_t x;
    int32_t y;
    int32_t z;
    uint32_t reserved;
    uint64_t expected_focus_epoch;
} SurfaceConfigureRequest;

typedef struct __attribute__((packed)) {
    uint16_t version;
    uint16_t flags;
    uint16_t path_length;
    uint16_t argument_length;
    char path[96];
    char argument[96];
    uint64_t pid;
    uint64_t result;
    uint64_t stdin_capability;
    uint64_t stdout_capability;
    uint64_t gpu_capability;
    uint64_t filesystem_capability;
    uint64_t input_capability;
} SpawnRequest;

typedef struct __attribute__((packed)) {
    uint16_t version;
    uint16_t flags;
    uint16_t path_length;
    uint16_t reserved;
    char path[128];
    uint64_t file_capability;
} FileOpenRequest;

typedef struct __attribute__((packed)) {
    uint16_t version;
    uint16_t flags;
    uint32_t reserved;
    uint64_t offset;
    uint64_t buffer;
    uint64_t length;
} FileIoRequest;

typedef struct __attribute__((packed)) {
    uint16_t version;
    uint16_t flags;
    uint16_t path_length;
    uint16_t reserved;
    char path[128];
    uint64_t output;
    uint64_t output_bytes;
} NamespaceRequest;

typedef struct __attribute__((packed)) {
    uint16_t name_length;
    uint8_t kind;
    uint8_t reserved;
    uint64_t size;
    char name[128];
} DirectoryRecord;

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

#define GPU_TELEMETRY_ACCELERATED_3D (1u << 0)

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t version;
    uint16_t command_count;
    uint32_t total_length;
    uint32_t frame_id;
} DisplayHeader;

typedef struct __attribute__((packed)) {
    uint16_t opcode;
    uint16_t flags;
    int32_t x;
    int32_t y;
    uint32_t w;
    uint32_t h;
    uint32_t color0;
    uint32_t color1;
    uint32_t payload_offset;
    uint32_t payload_length;
    uint16_t radius;
    uint8_t scale;
    uint8_t reserved;
} DisplayCommand;

typedef struct {
    char bytes[LINE_BYTES];
    uint16_t length;
    uint32_t color;
} TerminalLine;

typedef struct {
    char key[24];
    char value[96];
    uint8_t used;
} EnvironmentEntry;

typedef struct {
    uint32_t color;
    uint8_t glyph;
} TerminalCell;

typedef struct {
    TerminalLine lines[MAX_LINES];
    size_t line_start;
    size_t line_count;
    char edit[COMMAND_BYTES];
    size_t edit_length;
    size_t edit_cursor;
    char history[HISTORY_COUNT][COMMAND_BYTES];
    size_t history_count;
    size_t history_cursor;
    size_t scroll_offset;
    char working_directory[96];
    int last_status;
    char title[TAB_TITLE_BYTES];
    uint8_t initialized;
} TabState;

static ShellBootstrap boot;
static DisplayCommand commands[MAX_COMMANDS];
static uint8_t payload[PAYLOAD_BYTES];
static uint8_t display_bytes[DISPLAY_BYTES];
static uint8_t input_bytes[64];
static uint8_t ark_bytes[512];
static TerminalLine lines[MAX_LINES];
static size_t line_start;
static size_t line_count;
static char edit[COMMAND_BYTES];
static size_t edit_length;
static size_t edit_cursor;
static char history[HISTORY_COUNT][COMMAND_BYTES];
static size_t history_count;
static size_t history_cursor;
static size_t scroll_offset;
static EnvironmentEntry environment[ENV_COUNT];
static TerminalCell front_cells[MAX_GRID_ROWS][MAX_GRID_COLUMNS];
static TerminalCell back_cells[MAX_GRID_ROWS][MAX_GRID_COLUMNS];
static char working_directory[96] = "/";
static uint32_t frame_id;
static int first_frame = 1;
static int cell_buffer_valid;
static size_t grid_columns;
static size_t grid_rows;
static size_t previous_cursor_column;
static size_t previous_cursor_row;
static size_t dirty_chunks;
static int escape_state;
static unsigned escape_parameter;
static int last_status;
static TabState tabs[TAB_COUNT];
static size_t tab_count = 1;
static size_t active_tab;
static char editor_buffer[EDITOR_BYTES];
static size_t editor_length;
static size_t editor_cursor;
static size_t editor_scroll_line;
static char editor_path[128];
static int editor_active;
static int editor_modified;
static const char *editor_notice;
static uint8_t font_scale = 1;
static uint8_t active_font;
static uint8_t background_shader = 3;
static uint8_t star_auto_cycle = 1;
static uint8_t star_palette_index;
static uint16_t star_transition_frame;
static uint16_t star_hold_frames;
static uint32_t star_color_primary = C_CYAN;
static uint32_t star_color_secondary = C_MUTED;
static uint32_t star_from_primary = C_CYAN;
static uint32_t star_from_secondary = C_MUTED;
static uint32_t star_target_primary = 0x9ccfd8;
static uint32_t star_target_secondary = 0x31748f;
static uint64_t star_animation_frame;
static uint64_t star_last_frame_tsc;
static uint64_t star_resume_tsc;
static int render_retry_pending;
static int fps_overlay;
static GpuFrameTelemetry fps_telemetry;
static uint64_t fps_last_update_tsc;
static uint8_t directory_bytes[4096];

/* Cross-section shell helpers. Keep the implementations grouped by concern
 * below while making their exact ABI visible to the strict freestanding C11
 * build. */
static uint64_t file_open(const char *path, uint16_t flags);
void *memset(void *destination, int value, size_t length);
void *memcpy(void *destination, const void *source, size_t length);
static size_t string_length(const char *text);
static void append_text(char *destination, size_t capacity, size_t *length,
                        const char *text);
static int64_t system_call(uint64_t number, uint64_t capability, uint64_t operation,
                           uint64_t rights, void *buffer, uint64_t length,
                           uint64_t principal);
static int64_t file_transfer(uint64_t capability, uint64_t operation, uint64_t right,
                             uint64_t offset, void *buffer, size_t length);
static void capability_close(uint64_t capability);
static void execute_line(const char *line);
static void render_editor(void);
static int open_editor(const char *path);
static void append_integer(char *destination, size_t capacity, size_t *length, int64_t value);
static void shell_performance_report(void);

static uint64_t read_tsc(void) {
    uint32_t low, high;
    __asm__ volatile("rdtsc" : "=a"(low), "=d"(high));
    return ((uint64_t)high << 32) | low;
}

static int64_t namespace_call(const char *path, uint64_t operation, uint64_t right,
                              void *output, size_t output_bytes) {
    NamespaceRequest request;
    memset(&request, 0, sizeof(request));
    size_t length = string_length(path);
    if (!length || length > sizeof(request.path)) return -1;
    request.version = 1;
    request.path_length = (uint16_t)length;
    memcpy(request.path, path, length);
    request.output = (uint64_t)output;
    request.output_bytes = output_bytes;
    return system_call(SYSCALL_FILE_IO, boot.root_namespace_capability,
                       operation, right, &request, sizeof(request), boot.principal);
}

static int refresh_fps_telemetry(void) {
    GpuFrameTelemetry next;
    memset(&next, 0, sizeof(next));
    if (system_call(SYSCALL_SURFACE_CONTROL, boot.gpu_capability,
                    GPU_TELEMETRY_OPERATION, GPU_RIGHT_ADAPTER_QUERY,
                    &next, sizeof(next), boot.principal) < 0 || next.version != 1)
        return 0;
    fps_telemetry = next;
    fps_last_update_tsc = read_tsc();
    return 1;
}

static const char *builtin_names[] = {
    "help", "clear", "echo", "status", "ark", "pwd", "cd", "ls",
    "cat", "head", "wc", "grep", "hexdump", "cp", "touch", "test", "[", "printf", "which", "history", "export", "unset", "env", "whoami", "version", "objects",
    "drivers", "fs", "memory", "cpus", "uptime", "run", "hello", "fps", "edit", "mkdir",
    "nano", "vi", "calc", "showcase", "fetch", "tabs", "tab", "source", "sh", "true",
    "false", "font", "zoom", "shader", "play", "view", "perf", "trace", "neofetch", "exit"
};

void *memset(void *destination, int value, size_t length) {
    uint8_t *bytes = (uint8_t *)destination;
    for (size_t i = 0; i < length; ++i) bytes[i] = (uint8_t)value;
    return destination;
}

void *memcpy(void *destination, const void *source, size_t length) {
    uint8_t *to = (uint8_t *)destination;
    const uint8_t *from = (const uint8_t *)source;
    for (size_t i = 0; i < length; ++i) to[i] = from[i];
    return destination;
}

void *memmove(void *destination, const void *source, size_t length) {
    uint8_t *to = (uint8_t *)destination;
    const uint8_t *from = (const uint8_t *)source;
    if (to < from) {
        for (size_t i = 0; i < length; ++i) to[i] = from[i];
    } else if (to > from) {
        for (size_t i = length; i != 0; --i) to[i - 1] = from[i - 1];
    }
    return destination;
}

static size_t string_length(const char *text) {
    size_t length = 0;
    while (text[length]) ++length;
    return length;
}

static int string_equal(const char *left, const char *right) {
    while (*left && *right && *left == *right) { ++left; ++right; }
    return *left == *right;
}

static int string_starts(const char *text, const char *prefix) {
    while (*prefix) if (*text++ != *prefix++) return 0;
    return 1;
}

static int string_contains(const char *text, const char *needle) {
    if (!*needle) return 1;
    for (; *text; ++text) {
        const char *left = text, *right = needle;
        while (*left && *right && *left == *right) { ++left; ++right; }
        if (!*right) return 1;
    }
    return 0;
}

static void string_copy(char *destination, size_t capacity, const char *source) {
    if (!capacity) return;
    size_t index = 0;
    while (source[index] && index + 1 < capacity) {
        destination[index] = source[index];
        ++index;
    }
    destination[index] = 0;
}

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

static void console_log(const char *text) {
    system_call(SYSCALL_CONSOLE_WRITE, boot.console_capability, CONSOLE_OP,
                RIGHT_0, (void *)text, string_length(text), boot.principal);
}

static __attribute__((noreturn)) void process_exit(uint64_t code) {
    system_call(SYSCALL_EXIT, code, 0, 0, 0, 0, 0);
    for (;;) __asm__ volatile("ud2");
}

typedef struct {
    size_t count;
    size_t payload_length;
} RenderList;

static void render_reset(RenderList *list) {
    list->count = 0;
    list->payload_length = 0;
}

static DisplayCommand *render_command(RenderList *list, uint16_t opcode) {
    if (list->count >= MAX_COMMANDS) return 0;
    DisplayCommand *command = &commands[list->count++];
    memset(command, 0, sizeof(*command));
    command->opcode = opcode;
    return command;
}

static void render_clear(RenderList *list, uint32_t color) {
    DisplayCommand *command = render_command(list, OP_CLEAR);
    if (command) command->color0 = color;
}

static void render_rect(RenderList *list, int x, int y, unsigned w, unsigned h, uint32_t color) {
    DisplayCommand *command = render_command(list, OP_FILL);
    if (!command) return;
    command->x = x; command->y = y; command->w = w; command->h = h; command->color0 = color;
}

static void render_text_n(RenderList *list, int x, int y, uint32_t color,
                          const char *text, size_t length) {
    if (!length || list->payload_length + length > PAYLOAD_BYTES) return;
    DisplayCommand *command = render_command(list, OP_TEXT);
    if (!command) return;
    command->flags = TEXT_TRANSPARENT;
    command->x = x; command->y = y; command->color0 = color; command->scale = font_scale;
    command->reserved = active_font;
    command->payload_offset = (uint32_t)list->payload_length;
    command->payload_length = (uint32_t)length;
    memcpy(payload + list->payload_length, text, length);
    list->payload_length += length;
}

static void render_text(RenderList *list, int x, int y, uint32_t color, const char *text) {
    render_text_n(list, x, y, color, text, string_length(text));
}

static void render_gradient(RenderList *list, int x, int y, unsigned w, unsigned h,
                            uint32_t top, uint32_t bottom) {
    DisplayCommand *command = render_command(list, OP_GRADIENT);
    if (!command) return;
    command->x = x; command->y = y; command->w = w; command->h = h;
    command->color0 = top; command->color1 = bottom;
}

static void render_text_scaled(RenderList *list, int x, int y, uint32_t color,
                               const char *text, uint8_t scale) {
    size_t length = string_length(text);
    if (!length || list->payload_length + length > PAYLOAD_BYTES) return;
    DisplayCommand *command = render_command(list, OP_TEXT);
    if (!command) return;
    command->flags = TEXT_TRANSPARENT;
    command->x = x; command->y = y; command->color0 = color; command->scale = scale;
    command->reserved = 1; /* display/semibold face */
    command->payload_offset = (uint32_t)list->payload_length;
    command->payload_length = (uint32_t)length;
    memcpy(payload + list->payload_length, text, length);
    list->payload_length += length;
}

static int render_submit(RenderList *list) {
    size_t command_bytes = list->count * sizeof(DisplayCommand);
    size_t total = sizeof(DisplayHeader) + command_bytes + list->payload_length;
    if (!list->count || total > DISPLAY_BYTES) return 0;
    DisplayHeader header = { DISPLAY_MAGIC, DISPLAY_VERSION, (uint16_t)list->count,
                             (uint32_t)total, ++frame_id };
    memcpy(display_bytes, &header, sizeof(header));
    for (size_t i = 0; i < list->count; ++i) {
        DisplayCommand command = commands[i];
        if (command.opcode == OP_TEXT)
            command.payload_offset += (uint32_t)(sizeof(DisplayHeader) + command_bytes);
        memcpy(display_bytes + sizeof(DisplayHeader) + i * sizeof(DisplayCommand),
               &command, sizeof(command));
    }
    memcpy(display_bytes + sizeof(DisplayHeader) + command_bytes, payload, list->payload_length);
    return system_call(SYSCALL_DISPLAY_SUBMIT, boot.display_capability,
                       DISPLAY_OP, RIGHT_0, display_bytes, total,
                       boot.principal) >= 0;
}

static TerminalLine *new_line(uint32_t color) {
    size_t index;
    if (line_count < MAX_LINES) {
        index = (line_start + line_count++) % MAX_LINES;
    } else {
        index = line_start;
        line_start = (line_start + 1) % MAX_LINES;
    }
    TerminalLine *line = &lines[index];
    line->length = 0;
    line->color = color;
    line->bytes[0] = 0;
    scroll_offset = 0;
    return line;
}

static void terminal_write_n(const char *text, size_t length, uint32_t color) {
    TerminalLine *line = new_line(color);
    for (size_t i = 0; i < length; ++i) {
        char byte = text[i];
        if (byte == '\n') {
            line = new_line(color);
            continue;
        }
        if (line->length + 1 >= LINE_BYTES) line = new_line(color);
        line->bytes[line->length++] = byte;
        line->bytes[line->length] = 0;
    }
}

static void terminal_write(const char *text, uint32_t color) {
    terminal_write_n(text, string_length(text), color);
}

static void terminal_write_pair(const char *left, const char *right, uint32_t color) {
    char buffer[LINE_BYTES];
    size_t length = 0;
    while (*left && length + 1 < sizeof(buffer)) buffer[length++] = *left++;
    while (*right && length + 1 < sizeof(buffer)) buffer[length++] = *right++;
    buffer[length] = 0;
    terminal_write(buffer, color);
}

static void widget_border(const char *title, uint32_t color) {
    char buffer[WIDGET_WIDTH + 1];
    for (size_t index = 0; index < WIDGET_WIDTH; ++index) buffer[index] = '-';
    buffer[0] = '+';
    buffer[WIDGET_WIDTH - 1] = '+';
    if (title && *title) {
        size_t column = 3;
        buffer[column++] = ' ';
        while (*title && column + 2 < WIDGET_WIDTH) buffer[column++] = *title++;
        buffer[column] = ' ';
    }
    buffer[WIDGET_WIDTH] = 0;
    terminal_write(buffer, color);
}

static void widget_text_n(const char *text, size_t length, uint32_t color) {
    char buffer[WIDGET_WIDTH + 1];
    buffer[0] = '|';
    buffer[1] = ' ';
    buffer[2] = ' ';
    size_t column = 3;
    while (length && column + 2 < WIDGET_WIDTH) {
        uint8_t glyph = (uint8_t)*text++;
        buffer[column++] = glyph >= 32 && glyph < 127 ? (char)glyph : '?';
        --length;
    }
    while (column + 1 < WIDGET_WIDTH) buffer[column++] = ' ';
    buffer[column++] = '|';
    buffer[column] = 0;
    terminal_write(buffer, color);
}

static void widget_text(const char *text, uint32_t color) {
    widget_text_n(text, string_length(text), color);
}

static void widget_pair(const char *key, const char *value, uint32_t color) {
    char buffer[WIDGET_WIDTH];
    size_t length = 0;
    while (*key && length + 1 < sizeof(buffer)) buffer[length++] = *key++;
    while (length < 16 && length + 1 < sizeof(buffer)) buffer[length++] = ' ';
    while (*value && length + 1 < sizeof(buffer)) buffer[length++] = *value++;
    buffer[length] = 0;
    widget_text(buffer, color);
}

static void save_active_tab(void) {
    TabState *tab = &tabs[active_tab];
    memcpy(tab->lines, lines, sizeof(lines));
    tab->line_start = line_start;
    tab->line_count = line_count;
    memcpy(tab->edit, edit, sizeof(edit));
    tab->edit_length = edit_length;
    tab->edit_cursor = edit_cursor;
    memcpy(tab->history, history, sizeof(history));
    tab->history_count = history_count;
    tab->history_cursor = history_cursor;
    tab->scroll_offset = scroll_offset;
    string_copy(tab->working_directory, sizeof(tab->working_directory), working_directory);
    tab->last_status = last_status;
    tab->initialized = 1;
}

static void load_tab(size_t index) {
    TabState *tab = &tabs[index];
    active_tab = index;
    if (!tab->initialized) {
        memset(tab, 0, sizeof(*tab));
        string_copy(tab->working_directory, sizeof(tab->working_directory), "/");
        string_copy(tab->title, sizeof(tab->title), "shell");
        tab->initialized = 1;
    }
    memcpy(lines, tab->lines, sizeof(lines));
    line_start = tab->line_start;
    line_count = tab->line_count;
    memcpy(edit, tab->edit, sizeof(edit));
    edit_length = tab->edit_length;
    edit_cursor = tab->edit_cursor;
    memcpy(history, tab->history, sizeof(history));
    history_count = tab->history_count;
    history_cursor = tab->history_cursor;
    scroll_offset = tab->scroll_offset;
    string_copy(working_directory, sizeof(working_directory), tab->working_directory);
    last_status = tab->last_status;
    escape_state = 0;
    first_frame = 1;
    cell_buffer_valid = 0;
}

static void switch_tab(size_t index) {
    if (index >= tab_count || index == active_tab) return;
    save_active_tab();
    load_tab(index);
}

static void create_tab(void) {
    if (tab_count >= TAB_COUNT) {
        terminal_write("tabs: workspace limit reached", C_YELLOW);
        return;
    }
    save_active_tab();
    size_t index = tab_count++;
    memset(&tabs[index], 0, sizeof(tabs[index]));
    string_copy(tabs[index].working_directory, sizeof(tabs[index].working_directory),
                working_directory);
    string_copy(tabs[index].title, sizeof(tabs[index].title), "shell");
    tabs[index].initialized = 1;
    load_tab(index);
}

static void cycle_tab(int direction) {
    if (tab_count < 2) return;
    size_t next = direction < 0
        ? (active_tab ? active_tab - 1 : tab_count - 1)
        : (active_tab + 1) % tab_count;
    switch_tab(next);
}

static void reset_active_tab(void) {
    memset(&tabs[active_tab], 0, sizeof(tabs[active_tab]));
    memset(lines, 0, sizeof(lines));
    memset(history, 0, sizeof(history));
    line_start = line_count = 0;
    history_count = history_cursor = scroll_offset = 0;
    edit_length = edit_cursor = 0;
    edit[0] = 0;
    string_copy(working_directory, sizeof(working_directory), "/");
    last_status = 0;
    terminal_write("Tab reset", C_YELLOW);
    tabs[active_tab].initialized = 1;
    first_frame = 1;
    cell_buffer_valid = 0;
}

static void render_tabs(RenderList *list, int width) {
    if (tab_count < 2) return;
    int x = 12;
    for (size_t index = 0; index < tab_count; ++index) {
        char label[32]; size_t length = 0;
        if (index >= 9) label[length++] = (char)('0' + (index + 1) / 10);
        label[length++] = (char)('0' + (index + 1) % 10);
        label[length++] = ':';
        append_text(label, sizeof(label), &length,
                    tabs[index].title[0] ? tabs[index].title : "shell");
        label[length] = 0;
        unsigned tab_width = (unsigned)((string_length(label) + 2) *
                                        BASE_CELL_WIDTH * font_scale);
        if (x + (int)tab_width > width - 8) break;
        uint32_t background = index == active_tab ? C_LINE : C_BG;
        uint32_t foreground = index == active_tab ? C_TEXT : C_MUTED;
        render_rect(list, x, 4, tab_width, 40, background);
        if (index == active_tab) render_rect(list, x, 42, tab_width, 2, C_CYAN);
        render_text(list, x + 8, 7, foreground, label);
        x += (int)tab_width + 2;
    }
}

static void cell_buffer_clear(size_t rows, size_t columns) {
    for (size_t row = 0; row < rows; ++row) {
        for (size_t column = 0; column < columns; ++column) {
            back_cells[row][column].glyph = ' ';
            back_cells[row][column].color = C_TEXT;
        }
    }
}

static uint32_t interpolate_color(uint32_t from, uint32_t to,
                                  uint32_t numerator, uint32_t denominator) {
    uint32_t output = 0;
    for (unsigned shift = 0; shift <= 16; shift += 8) {
        uint32_t a = (from >> shift) & 0xff;
        uint32_t b = (to >> shift) & 0xff;
        uint32_t channel = a <= b ? a + (b - a) * numerator / denominator
                                  : a - (a - b) * numerator / denominator;
        output |= channel << shift;
    }
    return output;
}

/* Fixed-point shader math keeps the freestanding shell independent of libm.
 * The parabolic sine is smooth at the half-wave boundaries and stays within
 * [-1024, 1024]. */
static int wave_sine(int phase) {
    unsigned wrapped = (unsigned)phase & 255u;
    int sign = wrapped < 128u ? 1 : -1;
    unsigned x = wrapped & 127u;
    return sign * (int)(4u * x * (128u - x) / 16u);
}

static uint32_t hsv_to_rgb(unsigned hue, unsigned saturation, unsigned value) {
    hue %= 360u;
    if (saturation > 255u) saturation = 255u;
    if (value > 255u) value = 255u;
    unsigned chroma = value * saturation / 255u;
    unsigned section = hue / 60u;
    unsigned offset = hue % 60u;
    unsigned x = chroma * (section & 1u ? 60u - offset : offset) / 60u;
    unsigned red = 0, green = 0, blue = 0;
    if (section == 0) { red = chroma; green = x; }
    else if (section == 1) { red = x; green = chroma; }
    else if (section == 2) { green = chroma; blue = x; }
    else if (section == 3) { green = x; blue = chroma; }
    else if (section == 4) { red = x; blue = chroma; }
    else { red = chroma; blue = x; }
    unsigned minimum = value - chroma;
    return ((red + minimum) << 16) | ((green + minimum) << 8) | blue + minimum;
}

static void star_palette(unsigned index, uint32_t *primary, uint32_t *secondary) {
    static const uint32_t palettes[][2] = {
        {0xc4a7e7, 0x9ccfd8}, /* aurora */
        {0xeb6f92, 0xc4a7e7}, /* rose */
        {0x9ccfd8, 0x31748f}, /* ice */
        {0xf6c177, 0xea9a97}, /* ember */
    };
    index %= sizeof(palettes) / sizeof(palettes[0]);
    *primary = palettes[index][0];
    *secondary = palettes[index][1];
}

static void begin_star_transition(unsigned palette) {
    star_from_primary = star_color_primary;
    star_from_secondary = star_color_secondary;
    star_palette(palette, &star_target_primary, &star_target_secondary);
    star_palette_index = (uint8_t)(palette % 4);
    star_transition_frame = 1;
    star_hold_frames = 0;
}

static void advance_star_animation(void) {
    ++star_animation_frame;
    if (star_transition_frame) {
        const uint32_t duration = 48; /* four seconds at the 12 Hz animation cadence */
        uint32_t progress = star_transition_frame;
        if (progress > duration) progress = duration;
        /* smoothstep, scaled to 1024, avoids visible acceleration discontinuities */
        uint32_t t = progress * 1024 / duration;
        uint32_t smooth = t * t * (3072 - 2 * t) / (1024 * 1024);
        star_color_primary = interpolate_color(star_from_primary, star_target_primary,
                                               smooth, 1024);
        star_color_secondary = interpolate_color(star_from_secondary, star_target_secondary,
                                                 smooth, 1024);
        if (++star_transition_frame > duration) {
            star_transition_frame = 0;
            star_color_primary = star_target_primary;
            star_color_secondary = star_target_secondary;
        }
    } else if (star_auto_cycle && ++star_hold_frames >= 96) {
        begin_star_transition((star_palette_index + 1) % 4);
    }
}

static void render_background_region(RenderList *list, int x, int y,
                                     unsigned width, unsigned height) {
    render_rect(list, x, y, width, height, C_TERMINAL);
    int right = x + (int)width, bottom = y + (int)height;
    if (background_shader == 1) {
        for (unsigned star = 0; star < STAR_COUNT; ++star) {
            uint64_t drift = star_animation_frame / (6 + star % 7);
            int sx = (int)((star * 811u + star * star * 17u + 29u + drift) % boot.width);
            int sy = (int)((star * 419u + star * star * 31u + 71u + drift / 5) % boot.height);
            if (sx >= x && sx < right && sy >= y && sy < bottom) {
                unsigned pulse = (unsigned)((star_animation_frame / 8 + star * 5) % 37);
                unsigned size = pulse == 0 || star % 29 == 0 ? 2 : 1;
                render_rect(list, sx, sy, size, size,
                            (star + star_animation_frame / 12) % 7 == 0
                                ? star_color_primary : star_color_secondary);
            }
        }
    } else if (background_shader == 2) {
        for (int gx = ((x + 63) / 64) * 64; gx < right; gx += 64)
            render_rect(list, gx, y, 1, height, 0x242238);
        for (int gy = ((y + 63) / 64) * 64; gy < bottom; gy += 64)
            render_rect(list, x, gy, width, 1, 0x242238);
    } else if (background_shader == 3) {
        /* Pixel-wave fragment shader translated to bounded GPU rectangles.
         * Its 20x45 lattice, independent X/Y motion, 60-unit height range,
         * and scrolling HSV field follow the supplied shader's structure.
         * Every cell remains a GPU primitive; no framebuffer pixels are
         * composed in ring 3. */
        enum { X_PIXELS = 20, Y_PIXELS = 45, X_SPEED = 8, Y_SPEED = 1,
               Y_RANGE = 60 };
        int time = (int)star_animation_frame;
        int vertical = wave_sine(time / Y_SPEED) * (int)boot.height * 3 / (100 * 1024);
        int travelling_center = (int)boot.height / 2 +
            wave_sine(time * 3) * Y_RANGE * (int)boot.height / (100 * 1024) + vertical;
        for (int py = 0; py < Y_PIXELS; ++py) {
            int cell_top = py * (int)boot.height / Y_PIXELS;
            int cell_bottom = (py + 1) * (int)boot.height / Y_PIXELS;
            if (cell_bottom <= y || cell_top >= bottom) continue;
            for (int px = 0; px < X_PIXELS; ++px) {
                int cell_left = px * (int)boot.width / X_PIXELS;
                int cell_right = (px + 1) * (int)boot.width / X_PIXELS;
                if (cell_right <= x || cell_left >= right) continue;
                /* 154/256 approximates 1/(20*0.083) turns per X cell. */
                int horizontal = wave_sine(px * 154 + time * X_SPEED) *
                                 (int)boot.height / (8 * 1024);
                int wave_y = travelling_center - horizontal;
                int center_y = (cell_top + cell_bottom) / 2;
                int distance = center_y < wave_y ? wave_y - center_y : center_y - wave_y;
                unsigned hue = (unsigned)(time * 4 + px * 11 + py * 7) % 360u;
                unsigned value = center_y < wave_y ? 23u : 16u;
                unsigned saturation = 205u;
                /* A bright contour carries the wave. Keeping both half-planes
                 * dark retains terminal contrast instead of reproducing the
                 * reference shader's full-screen white step literally. */
                int band = (cell_bottom - cell_top) * 3;
                if (distance < band) {
                    value = 64u + (unsigned)(band - distance) * 112u / (unsigned)band;
                    saturation = 175u;
                }
                value += (unsigned)((px + py) & 3);
                uint32_t color = hsv_to_rgb(hue, saturation, value);
                int clipped_left = cell_left < x ? x : cell_left;
                int clipped_top = cell_top < y ? y : cell_top;
                int clipped_right = cell_right > right ? right : cell_right;
                int clipped_bottom = cell_bottom > bottom ? bottom : cell_bottom;
                render_rect(list, clipped_left, clipped_top,
                            (unsigned)(clipped_right - clipped_left),
                            (unsigned)(clipped_bottom - clipped_top), color);
            }
        }
    } else if (background_shader == 4) {
        /* Sparse vertical aurora ribbons; the phase moves their edges without
         * repainting a dense per-pixel gradient. */
        for (unsigned ribbon = 0; ribbon < 7; ++ribbon) {
            int center = (int)((ribbon * 311u + star_animation_frame * (2 + ribbon % 3))
                               % boot.width);
            int left = center - 18;
            int ribbon_right = center + 18;
            if (ribbon_right > x && left < right) {
                int clipped_left = left < x ? x : left;
                int clipped_right = ribbon_right > right ? right : ribbon_right;
                render_rect(list, clipped_left, y,
                            (unsigned)(clipped_right - clipped_left), height,
                            ribbon & 1 ? 0x14232b : 0x161d2b);
                if (center >= x && center < right)
                    render_rect(list, center, y, 1, height,
                                ribbon & 1 ? star_color_primary : star_color_secondary);
            }
        }
    }
}

static size_t cell_write(size_t row, size_t column, uint32_t color,
                         const char *text, size_t length, size_t columns) {
    if (row >= grid_rows) return column;
    for (size_t index = 0; index < length && column < columns; ++index, ++column) {
        uint8_t glyph = (uint8_t)text[index];
        back_cells[row][column].glyph = glyph >= 32 && glyph < 127 ? glyph : '?';
        back_cells[row][column].color = color;
    }
    return column;
}

static int cell_different(size_t row, size_t column) {
    if (!cell_buffer_valid) return back_cells[row][column].glyph != ' ';
    return front_cells[row][column].glyph != back_cells[row][column].glyph ||
           front_cells[row][column].color != back_cells[row][column].color;
}

static void render_cell_chunk(RenderList *list, size_t row, size_t first, size_t last,
                              int content_x, int content_y, int cell_width,
                              int cell_height, int paint_background) {
    char glyphs[DIRTY_CHUNK_CELLS];
    int x = content_x + (int)first * cell_width;
    int y = content_y + (int)row * cell_height;
    if (paint_background)
        render_background_region(list, x, y, (unsigned)((last - first) * cell_width),
                                 (unsigned)cell_height);
    ++dirty_chunks;

    size_t column = first;
    while (column < last) {
        uint32_t color = back_cells[row][column].color;
        size_t span = column;
        int visible = 0;
        while (span < last && back_cells[row][span].color == color) {
            glyphs[span - column] = (char)back_cells[row][span].glyph;
            if (back_cells[row][span].glyph != ' ') visible = 1;
            ++span;
        }
        if (visible) render_text_n(list, content_x + (int)column * cell_width, y + 1,
                                   color, glyphs, span - column);
        column = span;
    }
}

static void play_start_animation(void) {
    static const char *stages[] = {
        "physical memory map sealed",
        "authority graph verified",
        "ObjectFS mounted",
        "graphics command queue online",
        "input stream attached",
        "ring-3 emshell ready"
    };
    int height = (int)boot.height;
    int origin_x = boot.width > 900 ? 92 : 40;
    int origin_y = height > 600 ? 150 : 70;

    /* Startup must never delay input behind a CPU-speed-dependent loop. The
     * compositor presents this complete readiness card asynchronously, then
     * the terminal frame follows it in the bounded queue. A timed animation
     * belongs in the ordinary event loop, not on the shell's entry path. */
    RenderList list;
    render_reset(&list);
    render_clear(&list, C_BG);
    render_gradient(&list, 0, 0, boot.width, boot.height, C_BG, 0x232136);
    render_text_scaled(&list, origin_x, origin_y, C_TEXT, "EMURU", 1);
    render_text(&list, origin_x + 2, origin_y + 40, C_MUTED, "starting emshell");
    for (size_t row = 0; row < 6; ++row) {
        int y = origin_y + 86 + (int)row * 40;
        render_text(&list, origin_x, y, C_GREEN, "[ OK ]");
        render_text(&list, origin_x + 120, y, C_TEXT, stages[row]);
    }
    render_text(&list, origin_x, origin_y + 86 + 6 * 40, C_GREEN,
                "[READY]  interactive session");
    (void)render_submit(&list);
    first_frame = 1;
    cell_buffer_valid = 0;
}

static void render_boot_guard(void) {
    RenderList list;
    render_reset(&list);
    int origin_x = boot.width > 900 ? 92 : 40;
    int origin_y = boot.height > 600 ? 150 : 70;
    render_clear(&list, C_BG);
    render_gradient(&list, 0, 0, boot.width, boot.height, C_BG, 0x111827);
    render_text_scaled(&list, origin_x, origin_y, C_TEXT, "EMURU", 1);
    render_text(&list, origin_x + 2, origin_y + 40, C_MUTED, "starting emshell");
    (void)render_submit(&list);
}

static void render_shell(void) {
    RenderList list;
    render_reset(&list);
    int width = (int)boot.width;
    int height = (int)boot.height;
    int cell_width = BASE_CELL_WIDTH * font_scale;
    int cell_height = BASE_CELL_HEIGHT * font_scale;
    int content_x = 12;
    int content_y = tab_count > 1 ? 48 : 12;
    int content_w = width - 24;
    int content_h = height - content_y - 8;
    if (content_w < cell_width) content_w = cell_width;
    if (content_h < cell_height * 2) content_h = cell_height * 2;
    size_t columns = (size_t)(content_w / cell_width);
    size_t rows = (size_t)(content_h / cell_height);
    if (columns > MAX_GRID_COLUMNS) columns = MAX_GRID_COLUMNS;
    if (rows > MAX_GRID_ROWS) rows = MAX_GRID_ROWS;
    if (!columns) columns = 1;
    if (rows < 2) rows = 2;

    if (grid_columns != columns || grid_rows != rows) {
        grid_columns = columns;
        grid_rows = rows;
        cell_buffer_valid = 0;
    }

    int submitted_full_frame = first_frame;
    if (first_frame) {
        render_clear(&list, C_BG);
        if (tab_count > 1) {
            render_rect(&list, 0, 0, boot.width, 34, C_BG);
            render_tabs(&list, width);
        }
        render_background_region(&list, content_x, content_y, (unsigned)content_w,
                                 (unsigned)(rows * cell_height));
        first_frame = 0;
    }

    cell_buffer_clear(rows, columns);
    size_t output_rows = scroll_offset ? rows : rows - 1;
    size_t maximum_scroll = line_count > output_rows ? line_count - output_rows : 0;
    if (scroll_offset > maximum_scroll) scroll_offset = maximum_scroll;
    size_t available_lines = line_count > scroll_offset ? line_count - scroll_offset : 0;
    size_t shown = available_lines < output_rows ? available_lines : output_rows;
    size_t first = available_lines - shown;
    for (size_t row = 0; row < shown; ++row) {
        TerminalLine *line = &lines[(line_start + first + row) % MAX_LINES];
        size_t length = line->length < columns ? line->length : columns;
        cell_write(row, 0, line->color, line->bytes, length, columns);
    }

    size_t prompt_row = shown < rows ? shown : rows - 1;
    size_t prompt_column = 0;
    if (!scroll_offset) {
        prompt_column = cell_write(prompt_row, prompt_column, C_MUTED, working_directory,
                                   string_length(working_directory), columns);
        prompt_column = cell_write(prompt_row, prompt_column, C_TEXT, " $ ", 3, columns);
    }

    size_t available = prompt_column < columns ? columns - prompt_column : 0;
    size_t edit_start = 0;
    if (available && edit_cursor >= available) edit_start = edit_cursor - available + 1;
    size_t edit_visible = edit_length > edit_start ? edit_length - edit_start : 0;
    if (edit_visible > available) edit_visible = available;
    if (!scroll_offset)
        cell_write(prompt_row, prompt_column, C_TEXT, edit + edit_start, edit_visible, columns);
    size_t cursor_column = prompt_column;
    if (available) {
        cursor_column += edit_cursor - edit_start;
        if (cursor_column >= columns) cursor_column = columns - 1;
    } else cursor_column = columns - 1;

    dirty_chunks = 0;
    for (size_t row = 0; row < rows; ++row) {
        size_t first_dirty = columns;
        size_t last_dirty = 0;
        for (size_t column = 0; column < columns; ++column) {
            int cursor_damage = !scroll_offset && cell_buffer_valid &&
                ((row == previous_cursor_row && column == previous_cursor_column) ||
                 (row == prompt_row && column == cursor_column));
            if (cell_different(row, column) || cursor_damage) {
                if (first_dirty == columns) first_dirty = column;
                last_dirty = column + 1;
            }
        }
        while (first_dirty < last_dirty) {
            size_t chunk_end = first_dirty + DIRTY_CHUNK_CELLS;
            if (chunk_end > last_dirty) chunk_end = last_dirty;
            render_cell_chunk(&list, row, first_dirty, chunk_end, content_x, content_y,
                              cell_width, cell_height, !submitted_full_frame);
            first_dirty = chunk_end;
        }
    }
    if (!scroll_offset)
        render_rect(&list, content_x + (int)cursor_column * cell_width,
                    content_y + (int)prompt_row * cell_height + 1,
                    (unsigned)font_scale + 1,
                    (unsigned)(BASE_CELL_HEIGHT - 2) * font_scale, C_CYAN);
    if (fps_overlay) {
        char label[64]; size_t length = 0;
        uint64_t tenths = 0;
        if (fps_telemetry.interval_cycles && fps_telemetry.cycles_per_us)
            tenths = fps_telemetry.cycles_per_us * 10000000ull /
                     fps_telemetry.interval_cycles;
        append_integer(label, sizeof(label), &length, (int64_t)(tenths / 10));
        if (length + 1 < sizeof(label)) label[length++] = '.';
        append_integer(label, sizeof(label), &length, (int64_t)(tenths % 10));
        if (length + 5 < sizeof(label)) {
            label[length++] = ' '; label[length++] = 'F'; label[length++] = 'P'; label[length++] = 'S';
        }
        label[length] = 0;
        int overlay_width = (int)(length * BASE_CELL_WIDTH + 24);
        int overlay_x = width - overlay_width - 12;
        render_rect(&list, overlay_x, tab_count > 1 ? 48 : 12,
                    (unsigned)overlay_width, 28, C_BAR);
        render_text_scaled(&list, overlay_x + 12, tab_count > 1 ? 52 : 18,
                           C_GREEN, label, 1);
    }
    if (!render_submit(&list)) {
        if (submitted_full_frame) first_frame = 1;
        render_retry_pending = 1;
        return;
    }
    render_retry_pending = 0;

    for (size_t row = 0; row < rows; ++row)
        for (size_t column = 0; column < columns; ++column)
            front_cells[row][column] = back_cells[row][column];
    previous_cursor_row = prompt_row;
    previous_cursor_column = cursor_column;
    cell_buffer_valid = 1;
}

static EnvironmentEntry *environment_find(const char *key) {
    for (size_t i = 0; i < ENV_COUNT; ++i)
        if (environment[i].used && string_equal(environment[i].key, key)) return &environment[i];
    return 0;
}

static const char *environment_get(const char *key) {
    EnvironmentEntry *entry = environment_find(key);
    return entry ? entry->value : "";
}

static int environment_set(const char *key, const char *value) {
    if (!*key || string_length(key) >= sizeof(environment[0].key)) return 0;
    EnvironmentEntry *entry = environment_find(key);
    if (!entry) {
        for (size_t i = 0; i < ENV_COUNT; ++i) if (!environment[i].used) { entry = &environment[i]; break; }
    }
    if (!entry) return 0;
    entry->used = 1;
    string_copy(entry->key, sizeof(entry->key), key);
    string_copy(entry->value, sizeof(entry->value), value);
    return 1;
}

static void environment_unset(const char *key) {
    EnvironmentEntry *entry = environment_find(key);
    if (entry) entry->used = 0;
}

// Normalize a path, resolving '.' and '..' and handling relative paths.
static int normalize_path(const char *input, char *output, size_t capacity) {
    // Build an absolute candidate: if input starts with '/', use it; else join with working_directory.
    char temp[256];
    if (!input || !*input) return 0;
    if (input[0] == '/') {
        string_copy(temp, sizeof(temp), input);
    } else {
        // join working_directory and input
        size_t wdlen = string_length(working_directory);
        if (wdlen + 1 + string_length(input) + 1 > sizeof(temp)) return 0;
        memcpy(temp, working_directory, wdlen);
        if (wdlen > 1 && temp[wdlen - 1] != '/') { temp[wdlen++] = '/'; }
        memcpy(temp + wdlen, input, string_length(input) + 1);
    }

    // Tokenize and resolve with an explicit segment stack. Keeping the
    // surviving spans fixes cases such as /home/a/../b, where a second pass
    // over the uncollapsed source would otherwise resurrect "a".
    const char *p = temp;
    const char *segments[32];
    size_t segment_lengths[32];
    size_t seg_count = 0;
    while (*p) {
        while (*p == '/') ++p;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != '/') ++p;
        size_t len = (size_t)(p - start);
        if (len == 0) continue;
        if (len == 1 && start[0] == '.') continue;
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            if (seg_count) --seg_count;
            continue;
        }
        if (seg_count >= sizeof(segments)/sizeof(segments[0])) return 0;
        segments[seg_count] = start;
        segment_lengths[seg_count++] = len;
    }

    // Reconstruct
    size_t out = 0;
    if (!seg_count) {
        if (capacity < 2) return 0;
        output[0] = '/'; output[1] = 0; return 1;
    }
    for (size_t sidx = 0; sidx < seg_count; ++sidx) {
        size_t len = segment_lengths[sidx];
        if (out + 1 >= capacity) return 0;
        output[out++] = '/';
        if (out + len >= capacity) return 0;
        memcpy(output + out, segments[sidx], len);
        out += len;
    }
    if (out >= capacity) return 0;
    output[out] = 0;
    return 1;
}

// Attempt to open a path, resolving relative paths against PATH if necessary.
static uint64_t resolve_and_open(const char *path, uint16_t flags) {
    if (!path || !*path) return 0;
    // Absolute
    if (path[0] == '/') return file_open(path, flags);
    // Relative: normalize against working_directory
    char candidate[128];
    if (normalize_path(path, candidate, sizeof(candidate))) {
        return file_open(candidate, flags);
    }
    // If PATH contains entries, search them
    const char *path_env = environment_get("PATH");
    if (!path_env || !*path_env) return 0;
    char buffer[128]; size_t pos = 0;
    size_t len = string_length(path_env);
    for (size_t i = 0; i <= len; ++i) {
        char c = i < len ? path_env[i] : ':';
        if (c == ':') {
            if (pos > 0) {
                buffer[pos] = 0;
                // join buffer + '/' + path
                char joined[128]; size_t b = string_length(buffer);
                if (b + 1 + string_length(path) + 1 < sizeof(joined)) {
                    memcpy(joined, buffer, b);
                    if (joined[b - 1] != '/') joined[b++] = '/';
                    memcpy(joined + b, path, string_length(path) + 1);
                    uint64_t f = file_open(joined, flags);
                    if (f) return f;
                }
            }
            pos = 0;
        } else {
            if (pos + 1 < sizeof(buffer)) buffer[pos++] = c;
        }
    }
    return 0;
}

// Execute a script present in a capability by reading and running lines through the shell parser.
static int execute_script_from_capability(uint64_t file_cap) {
    if (!file_cap) return 1;
    // read file into a buffer (limited size)
    char buffer[4096]; size_t offset = 0;
    for (;;) {
        int64_t fetched = file_transfer(file_cap, FS_READ_OP, FILE_READ_RIGHT, offset, buffer + offset, sizeof(buffer) - offset);
        if (fetched < 0) { capability_close(file_cap); terminal_write("script: read failed", C_RED); return 1; }
        if (!fetched) break;
        offset += (size_t)fetched;
        if (offset + 1 >= sizeof(buffer)) break;
    }
    capability_close(file_cap);
    if (!offset) return 0;
    // Null-terminate
    if (offset >= sizeof(buffer)) offset = sizeof(buffer) - 1;
    buffer[offset] = 0;
    // Split into lines and execute
    size_t start = 0;
    for (size_t i = 0; i <= offset; ++i) {
        if (i == offset || buffer[i] == '\n') {
            size_t len = i - start;
            if (len) {
                char line[256]; size_t copy = len < sizeof(line) - 1 ? len : sizeof(line) - 1;
                memcpy(line, buffer + start, copy); line[copy] = 0;
                execute_line(line);
            }
            start = i + 1;
        }
    }
    return 0;
}

static void append_text(char *destination, size_t capacity, size_t *length, const char *text) {
    while (*text && *length + 1 < capacity) destination[(*length)++] = *text++;
}

static void append_decimal(char *destination, size_t capacity, size_t *length, unsigned value) {
    char reversed[16]; size_t count = 0;
    do { reversed[count++] = (char)('0' + value % 10); value /= 10; } while (value && count < sizeof(reversed));
    while (count && *length + 1 < capacity) destination[(*length)++] = reversed[--count];
}

static void append_integer(char *destination, size_t capacity, size_t *length, int64_t value) {
    uint64_t magnitude;
    if (value < 0) {
        if (*length + 1 < capacity) destination[(*length)++] = '-';
        magnitude = (uint64_t)(-(value + 1)) + 1;
    } else magnitude = (uint64_t)value;
    char reversed[24]; size_t count = 0;
    do { reversed[count++] = (char)('0' + magnitude % 10); magnitude /= 10; }
    while (magnitude && count < sizeof(reversed));
    while (count && *length + 1 < capacity) destination[(*length)++] = reversed[--count];
}

static size_t tokenize(const char *source, char *storage, char **arguments) {
    size_t count = 0, output = 0, index = 0;
    while (source[index] && count < MAX_ARGS) {
        while (source[index] == ' ' || source[index] == '\t') ++index;
        if (!source[index]) break;
        arguments[count++] = &storage[output];
        char quote = 0;
        while (source[index]) {
            char byte = source[index];
            if (!quote && (byte == ' ' || byte == '\t')) break;
            if (byte == '\\' && quote != '\'' && source[index + 1]) {
                byte = source[++index];
            } else if ((byte == '\'' || byte == '"')) {
                if (!quote) { quote = byte; ++index; continue; }
                if (quote == byte) { quote = 0; ++index; continue; }
            } else if (byte == '$' && quote != '\'') {
                ++index;
                char key[24]; size_t key_length = 0;
                if (source[index] == '?') { key[0] = '?'; key_length = 1; ++index; }
                else while (((source[index] >= 'a' && source[index] <= 'z') ||
                             (source[index] >= 'A' && source[index] <= 'Z') ||
                             (source[index] >= '0' && source[index] <= '9') || source[index] == '_') &&
                            key_length + 1 < sizeof(key)) key[key_length++] = source[index++];
                key[key_length] = 0;
                if (key[0] == '?' && !key[1]) {
                    append_decimal(storage, TOKEN_BYTES, &output, (unsigned)last_status);
                } else append_text(storage, TOKEN_BYTES, &output, environment_get(key));
                continue;
            }
            if (output + 1 < TOKEN_BYTES) storage[output++] = byte;
            ++index;
        }
        if (output < TOKEN_BYTES) storage[output++] = 0;
        while (source[index] == ' ' || source[index] == '\t') ++index;
    }
    return count;
}

static int ark_request_named(const char *operation, const char *title) {
    memset(ark_bytes, 0, sizeof(ark_bytes));
    string_copy((char *)ark_bytes, sizeof(ark_bytes), operation);
    int64_t result = system_call(SYSCALL_ARK_REQUEST, boot.ark_capability, ARK_OP, RIGHT_0,
                                 ark_bytes, sizeof(ark_bytes), boot.principal);
    widget_border(title, C_CYAN);
    if (result < 0) {
        widget_text("ark syscall denied by kernel", C_RED);
        widget_border(0, C_LINE);
        return 1;
    }
    size_t start = 0;
    for (size_t index = 0; index <= (size_t)result; ++index) {
        if (index == (size_t)result || ark_bytes[index] == '\n') {
            if (index > start) widget_text_n((char *)ark_bytes + start, index - start, C_TEXT);
            start = index + 1;
        }
    }
    if (!result) widget_text("(no response)", C_MUTED);
    widget_border(0, C_LINE);
    return 0;
}

static int ark_request(const char *operation) {
    return ark_request_named(operation, "ark authority");
}

static uint64_t file_open(const char *path, uint16_t flags) {
    FileOpenRequest request;
    memset(&request, 0, sizeof(request));
    size_t length = string_length(path);
    if (!length || length > sizeof(request.path)) return 0;
    request.version = 1;
    request.flags = flags;
    request.path_length = (uint16_t)length;
    memcpy(request.path, path, length);
    int64_t result = system_call(SYSCALL_FILE_IO, boot.root_namespace_capability,
                                 FS_OPEN_OP, ROOT_OPEN_RIGHT,
                                 &request, sizeof(request), boot.principal);
    return result < 0 ? 0 : request.file_capability;
}

static int64_t file_transfer(uint64_t capability, uint64_t operation, uint64_t right,
                             uint64_t offset, void *buffer, size_t length) {
    FileIoRequest request;
    memset(&request, 0, sizeof(request));
    request.version = 1;
    request.offset = offset;
    request.buffer = (uint64_t)buffer;
    request.length = length;
    return system_call(SYSCALL_FILE_IO, capability, operation, right,
                       &request, sizeof(request), boot.principal);
}

static void capability_close(uint64_t capability) {
    if (capability)
        system_call(SYSCALL_CAPABILITY_CLOSE, capability, 1, 0, 0, 0, boot.principal);
}

static int trace_export(const char *path) {
    uint64_t file = file_open(path, OPEN_WRITE | OPEN_CREATE | OPEN_TRUNCATE);
    if (!file) {
        terminal_write("trace: cannot create export file", C_RED);
        return 1;
    }
    uint64_t offset = 0;
    uint64_t dropped = 0;
    TraceExportPage page;
    int64_t cpu_count = system_call(
        SYSCALL_TRACE_CONTROL, boot.ark_capability, TRACE_CPU_COUNT_OP,
        TRACE_READ_RIGHT, 0, 0, boot.principal);
    if (cpu_count <= 0 || cpu_count > 64) {
        capability_close(file);
        terminal_write("trace: invalid kernel CPU count", C_RED);
        return 1;
    }
    for (uint16_t cpu = 0; cpu < (uint16_t)cpu_count; ++cpu) {
        uint64_t after = UINT64_MAX;
        for (;;) {
            memset(&page, 0, sizeof(page));
            page.header.version = 1;
            page.header.record_size = sizeof(TraceRecord);
            page.header.cpu = cpu;
            page.header.after_sequence = after;
            int64_t bytes = system_call(
                SYSCALL_TRACE_CONTROL, boot.ark_capability, TRACE_SNAPSHOT_OP,
                TRACE_READ_RIGHT, &page, sizeof(page), boot.principal);
            if (bytes < (int64_t)sizeof(TraceExportHeader)) {
                capability_close(file);
                terminal_write("trace: kernel export failed", C_RED);
                return 1;
            }
            if (!page.header.count) break;
            if (file_transfer(file, FS_WRITE_OP, FILE_WRITE_RIGHT, offset,
                              &page, (size_t)bytes) != bytes) {
                capability_close(file);
                terminal_write("trace: file write failed", C_RED);
                return 1;
            }
            offset += (uint64_t)bytes;
            dropped += page.header.dropped;
            after = page.header.next_sequence;
            if (page.header.count < 64) break;
        }
    }
    capability_close(file);
    char report[LINE_BYTES]; size_t length = 0;
    append_text(report, sizeof(report), &length, "trace: exported bytes=");
    append_decimal(report, sizeof(report), &length, (unsigned)offset);
    append_text(report, sizeof(report), &length, " dropped=");
    append_decimal(report, sizeof(report), &length, (unsigned)dropped);
    report[length] = 0;
    terminal_write(report, dropped ? C_YELLOW : C_GREEN);
    return 0;
}

static size_t editor_line_for_offset(size_t offset) {
    size_t line = 0;
    if (offset > editor_length) offset = editor_length;
    for (size_t index = 0; index < offset; ++index)
        if (editor_buffer[index] == '\n') ++line;
    return line;
}

static size_t editor_column_for_offset(size_t offset) {
    size_t column = 0;
    if (offset > editor_length) offset = editor_length;
    while (offset && editor_buffer[offset - 1] != '\n') { --offset; ++column; }
    return column;
}

static size_t editor_line_start(size_t target_line) {
    size_t line = 0;
    for (size_t index = 0; index < editor_length; ++index) {
        if (line == target_line) return index;
        if (editor_buffer[index] == '\n') ++line;
    }
    return editor_length;
}

static void editor_move_vertical(int direction) {
    size_t line = editor_line_for_offset(editor_cursor);
    size_t column = editor_column_for_offset(editor_cursor);
    if (direction < 0) {
        if (!line) return;
        --line;
    } else {
        size_t next = editor_line_start(line + 1);
        if (next >= editor_length) return;
        ++line;
    }
    size_t start = editor_line_start(line);
    size_t end = start;
    while (end < editor_length && editor_buffer[end] != '\n') ++end;
    editor_cursor = start + (column < end - start ? column : end - start);
}

static int save_editor(void) {
    uint64_t file = file_open(editor_path, OPEN_WRITE | OPEN_CREATE | OPEN_TRUNCATE);
    if (!file) {
        editor_notice = "save denied";
        return 0;
    }
    int64_t written = file_transfer(file, FS_WRITE_OP, FILE_WRITE_RIGHT, 0,
                                    editor_buffer, editor_length);
    capability_close(file);
    if (written < 0 || (size_t)written != editor_length) {
        editor_notice = "save failed";
        return 0;
    }
    editor_modified = 0;
    editor_notice = "saved to ObjectFS";
    return 1;
}

static int open_editor(const char *path) {
    if (!path || !*path || !normalize_path(path, editor_path, sizeof(editor_path))) {
        terminal_write("edit: expected a valid path", C_RED);
        return 1;
    }
    editor_length = editor_cursor = editor_scroll_line = 0;
    editor_buffer[0] = 0;
    uint64_t file = file_open(editor_path, OPEN_READ);
    if (file) {
        int64_t count = file_transfer(file, FS_READ_OP, FILE_READ_RIGHT, 0,
                                      editor_buffer, sizeof(editor_buffer) - 1);
        capability_close(file);
        if (count < 0) {
            terminal_write_pair("edit: read failed: ", editor_path, C_RED);
            return 1;
        }
        editor_length = (size_t)count;
        editor_buffer[editor_length] = 0;
    }
    editor_active = 1;
    editor_modified = 0;
    editor_notice = file ? "opened from ObjectFS" : "new file";
    escape_state = 0;
    first_frame = 1;
    cell_buffer_valid = 0;
    return 0;
}

static void close_editor(void) {
    editor_active = 0;
    first_frame = 1;
    cell_buffer_valid = 0;
    terminal_write_pair(editor_modified ? "edit: unsaved changes left in " : "edit: closed ",
                        editor_path, editor_modified ? C_YELLOW : C_MUTED);
}

static void render_editor(void) {
    RenderList list;
    render_reset(&list);
    int width = (int)boot.width;
    int height = (int)boot.height;
    int cell_width = BASE_CELL_WIDTH * font_scale;
    int cell_height = BASE_CELL_HEIGHT * font_scale;
    size_t rows = height > cell_height ? (size_t)height / (size_t)cell_height : 2;
    size_t columns = width > cell_width ? (size_t)width / (size_t)cell_width : 1;
    if (rows > MAX_GRID_ROWS) rows = MAX_GRID_ROWS;
    if (columns > MAX_GRID_COLUMNS) columns = MAX_GRID_COLUMNS;
    if (rows < 4) rows = 4;
    if (columns < 8) columns = 8;
    size_t visible_rows = rows - 3;
    size_t text_column = 6;
    size_t cursor_line = editor_line_for_offset(editor_cursor);
    size_t cursor_column = editor_column_for_offset(editor_cursor);
    if (cursor_line < editor_scroll_line) editor_scroll_line = cursor_line;
    if (cursor_line >= editor_scroll_line + visible_rows)
        editor_scroll_line = cursor_line - visible_rows + 1;

    if (grid_columns != columns || grid_rows != rows) {
        grid_columns = columns;
        grid_rows = rows;
        cell_buffer_valid = 0;
    }
    int submitted_full_frame = first_frame;
    if (first_frame) {
        render_clear(&list, C_BG);
        first_frame = 0;
    }
    cell_buffer_clear(rows, columns);
    size_t header_column = 1;
    header_column = cell_write(0, header_column, C_CYAN, "emedit", 6, columns);
    header_column = cell_write(0, header_column, C_MUTED, "  ", 2, columns);
    header_column = cell_write(0, header_column, C_TEXT, editor_path,
                               string_length(editor_path), columns);
    if (editor_modified)
        cell_write(0, header_column, C_YELLOW, "  [+]", 5, columns);

    size_t offset = editor_line_start(editor_scroll_line);
    size_t line_number = editor_scroll_line;
    char number[8];
    for (size_t row = 0; row < visible_rows && offset <= editor_length; ++row, ++line_number) {
        size_t number_length = 0;
        size_t value = line_number + 1;
        char reverse[8];
        do { reverse[number_length++] = (char)('0' + value % 10); value /= 10; }
        while (value && number_length < sizeof(reverse));
        for (size_t i = 0; i < number_length; ++i) number[i] = reverse[number_length - i - 1];
        size_t number_column = number_length < 4 ? 4 - number_length : 0;
        cell_write(row + 2, number_column, C_MUTED, number, number_length, columns);
        cell_write(row + 2, 4, C_LINE, "|", 1, columns);
        size_t end = offset;
        while (end < editor_length && editor_buffer[end] != '\n') ++end;
        size_t length = end - offset;
        if (length > columns - text_column) length = columns - text_column;
        if (length)
            cell_write(row + 2, text_column, C_TEXT, editor_buffer + offset,
                       length, columns);
        if (end >= editor_length) break;
        offset = end + 1;
    }
    cell_write(rows - 1, 1, C_MUTED, "^S save   ^Q quit", 18, columns);
    if (editor_notice && columns > 42)
        cell_write(rows - 1, 24, editor_modified ? C_YELLOW : C_GREEN,
                   editor_notice, string_length(editor_notice), columns);

    size_t screen_row = cursor_line - editor_scroll_line;
    size_t cursor_screen_row = screen_row + 2;
    size_t cursor_screen_column = cursor_column + text_column;
    if (cursor_screen_column >= columns) cursor_screen_column = columns - 1;

    dirty_chunks = 0;
    for (size_t row = 0; row < rows; ++row) {
        size_t first_dirty = columns;
        size_t last_dirty = 0;
        for (size_t column = 0; column < columns; ++column) {
            int cursor_damage = cell_buffer_valid &&
                ((row == previous_cursor_row && column == previous_cursor_column) ||
                 (row == cursor_screen_row && column == cursor_screen_column));
            if (cell_different(row, column) || cursor_damage) {
                if (first_dirty == columns) first_dirty = column;
                last_dirty = column + 1;
            }
        }
        while (first_dirty < last_dirty) {
            size_t chunk_end = first_dirty + DIRTY_CHUNK_CELLS;
            if (chunk_end > last_dirty) chunk_end = last_dirty;
            render_cell_chunk(&list, row, first_dirty, chunk_end, 0, 0,
                              cell_width, cell_height, !submitted_full_frame);
            first_dirty = chunk_end;
        }
    }
    if (screen_row < visible_rows)
        render_rect(&list, (int)cursor_screen_column * cell_width,
                    (int)cursor_screen_row * cell_height + 1,
                    (unsigned)font_scale + 1,
                    (unsigned)(BASE_CELL_HEIGHT - 2) * font_scale, C_CYAN);
    if (!render_submit(&list)) { render_retry_pending = 1; return; }
    render_retry_pending = 0;

    for (size_t row = 0; row < rows; ++row)
        for (size_t column = 0; column < columns; ++column)
            front_cells[row][column] = back_cells[row][column];
    previous_cursor_row = cursor_screen_row;
    previous_cursor_column = cursor_screen_column;
    cell_buffer_valid = 1;
}

static void editor_insert(uint8_t byte) {
    if (editor_length + 1 >= sizeof(editor_buffer)) {
        editor_notice = "8 KiB document limit";
        return;
    }
    memmove(editor_buffer + editor_cursor + 1, editor_buffer + editor_cursor,
            editor_length - editor_cursor + 1);
    editor_buffer[editor_cursor++] = (char)byte;
    ++editor_length;
    editor_modified = 1;
    editor_notice = "modified";
}

static void change_font_scale(int direction) {
    uint8_t next = font_scale;
    if (direction > 0 && next < 4) ++next;
    if (direction < 0 && next > 1) --next;
    if (next == font_scale) return;
    font_scale = next;
    first_frame = 1;
    cell_buffer_valid = 0;
}

static void editor_delete_forward(void) {
    if (editor_cursor >= editor_length) return;
    memmove(editor_buffer + editor_cursor, editor_buffer + editor_cursor + 1,
            editor_length - editor_cursor);
    --editor_length;
    editor_modified = 1;
    editor_notice = "modified";
}

static void handle_editor_csi(unsigned parameter) {
    if (parameter == 3) editor_delete_forward();
    else if (parameter == 5) {
        for (size_t row = 0; row < 12; ++row) editor_move_vertical(-1);
    } else if (parameter == 6) {
        for (size_t row = 0; row < 12; ++row) editor_move_vertical(1);
    } else if (parameter == 43) change_font_scale(1);
    else if (parameter == 45) change_font_scale(-1);
}

static void handle_editor_input(uint8_t byte) {
    if (escape_state) {
        if (escape_state == 1) { escape_state = byte == '[' ? 2 : 0; return; }
        if (escape_state == 2 && byte >= '0' && byte <= '9') {
            escape_parameter = (unsigned)(byte - '0');
            escape_state = 3;
            return;
        }
        if (escape_state == 3) {
            if (byte >= '0' && byte <= '9') {
                escape_parameter = escape_parameter * 10 + (unsigned)(byte - '0');
                return;
            }
            escape_state = 0;
            if (byte == '~') handle_editor_csi(escape_parameter);
            return;
        }
        escape_state = 0;
        if (byte == 'A') editor_move_vertical(-1);
        else if (byte == 'B') editor_move_vertical(1);
        else if (byte == 'C' && editor_cursor < editor_length) ++editor_cursor;
        else if (byte == 'D' && editor_cursor) --editor_cursor;
        else if (byte == 'H') editor_cursor = editor_line_start(editor_line_for_offset(editor_cursor));
        else if (byte == 'F') {
            while (editor_cursor < editor_length && editor_buffer[editor_cursor] != '\n')
                ++editor_cursor;
        }
        return;
    }
    if (byte == 0x1b) { escape_state = 1; return; }
    if (byte == 19) { save_editor(); return; }
    if (byte == 17) { close_editor(); return; }
    if (byte == 0x7f) {
        if (editor_cursor) {
            memmove(editor_buffer + editor_cursor - 1, editor_buffer + editor_cursor,
                    editor_length - editor_cursor + 1);
            --editor_cursor; --editor_length; editor_modified = 1;
        }
        return;
    }
    if (byte == '\t') { for (size_t i = 0; i < 4; ++i) editor_insert(' '); return; }
    if (byte == '\n' || (byte >= 32 && byte < 127)) editor_insert(byte);
}

static int syscall_error(int64_t result) {
    return result < 0 && result >= -4095;
}

static int spawn_process(const char *path, const char *argument,
                         uint64_t stdin_capability, SpawnRequest *request) {
    memset(request, 0, sizeof(*request));
    request->flags = SPAWN_FLAG_CONSOLE;
    if (stdin_capability) {
        request->flags |= SPAWN_FLAG_STDIN_PIPE;
        request->stdin_capability = stdin_capability;
    }
    if (string_equal(path, "/system/bin/fps") ||
        string_equal(path, "/system/bin/media")) {
        request->flags |= SPAWN_FLAG_GPU_SURFACE;
        request->gpu_capability = boot.gpu_capability;
    }
    if (string_equal(path, "/system/bin/media")) {
        request->flags |= SPAWN_FLAG_FILESYSTEM_READ | SPAWN_FLAG_INPUT;
        request->filesystem_capability = boot.root_namespace_capability;
        request->input_capability = boot.input_capability;
    }
    size_t path_length = string_length(path);
    size_t argument_length = string_length(argument);
    if (!path_length || path_length > sizeof(request->path) ||
        argument_length > sizeof(request->argument)) {
        terminal_write("run: executable path or argument is too long", C_RED);
        return 0;
    }
    request->version = 1;
    request->path_length = (uint16_t)path_length;
    request->argument_length = (uint16_t)argument_length;
    memcpy(request->path, path, path_length);
    memcpy(request->argument, argument, argument_length);
    int64_t pid = system_call(SYSCALL_PROCESS_CONTROL, boot.launcher_capability,
                              PROCESS_SPAWN_OP, PROCESS_SPAWN_RIGHT,
                              request, sizeof(*request), boot.principal);
    if (syscall_error(pid)) {
        terminal_write("run: kernel denied process creation", C_RED);
        return 0;
    }
    if (string_equal(path, "/system/bin/fps")) return 1;

    char pid_text[24]; size_t pid_length = 0;
    append_decimal(pid_text, sizeof(pid_text), &pid_length, (unsigned)pid);
    pid_text[pid_length] = 0;
    widget_border("process", C_CYAN);
    widget_pair("IMAGE", path, C_TEXT);
    widget_pair("PID", pid_text, C_MUTED);
    widget_pair("STATE", "running", C_GREEN);
    widget_border(0, C_LINE);
    return 1;
}

static int64_t wait_process(SpawnRequest *request) {
    return system_call(SYSCALL_PROCESS_CONTROL, boot.launcher_capability,
                       PROCESS_WAIT_OP, PROCESS_WAIT_RIGHT,
                       request, sizeof(*request), boot.principal);
}

static int reap_process(SpawnRequest *request) {
    return system_call(SYSCALL_PROCESS_CONTROL, boot.launcher_capability,
                       PROCESS_REAP_OP, PROCESS_WAIT_RIGHT,
                       request, sizeof(*request), boot.principal) == 0;
}

static int emit_process_output(SpawnRequest *request, const char *redirect_path, int plain) {
    char child_output[512];
    int64_t output_length = system_call(SYSCALL_PIPE_IO, request->stdout_capability,
                                        PIPE_READ_OP, PIPE_READ_RIGHT,
                                        child_output, sizeof(child_output), boot.principal);
    // The caller invokes this only after wait completed. An empty open pipe or
    // a closed empty pipe therefore both mean the child produced no stdout.
    if (output_length == -11 || output_length == -32) {
        capability_close(request->stdout_capability);
        return 1;
    }
    if (syscall_error(output_length)) {
        capability_close(request->stdout_capability);
        terminal_write("stdout: pipe read failed", C_RED);
        return 0;
    }
    if (output_length > 0 && redirect_path && *redirect_path) {
        uint64_t file = file_open(redirect_path, OPEN_WRITE | OPEN_CREATE | OPEN_TRUNCATE);
        if (!file || file_transfer(file, FS_WRITE_OP, FILE_WRITE_RIGHT, 0,
                                   child_output, (size_t)output_length) != output_length) {
            capability_close(file);
            capability_close(request->stdout_capability);
            terminal_write("redirect: ObjectFS write failed", C_RED);
            return 0;
        }
        capability_close(file);
        widget_border("redirect", C_CYAN);
        widget_pair("TARGET", redirect_path, C_TEXT);
        widget_pair("BYTES", "written through FileHandleObject", C_GREEN);
        widget_border(0, C_LINE);
    } else if (output_length > 0 && plain) {
        terminal_write_n(child_output, (size_t)output_length, C_TEXT);
    } else if (output_length > 0) {
        widget_border("stdout", C_CYAN);
        size_t start = 0;
        for (size_t index = 0; index <= (size_t)output_length; ++index) {
            if (index == (size_t)output_length || child_output[index] == '\n') {
                if (index > start) widget_text_n(child_output + start, index - start, C_TEXT);
                start = index + 1;
            }
        }
        widget_border(0, C_LINE);
    }
    capability_close(request->stdout_capability);
    return 1;
}

static int report_process_result(const char *path, int64_t status, int plain) {
    if (plain && !syscall_error(status) && status == 0) return 0;
    widget_border("process complete", C_CYAN);
    widget_pair("IMAGE", path, C_TEXT);
    if (syscall_error(status)) {
        widget_pair("RESULT", "wait denied", C_RED);
        widget_border(0, C_LINE);
        return 1;
    }
    uint64_t raw = (uint64_t)status;
    if (raw & (1ull << 63)) {
        char vector_text[24]; size_t vector_length = 0;
        unsigned vector = (unsigned)((raw >> 48) & 0x7fffu);
        append_decimal(vector_text, sizeof(vector_text), &vector_length, vector);
        vector_text[vector_length] = 0;
        widget_pair("RESULT", "fault contained; shell remains alive", C_RED);
        widget_pair("VECTOR", vector_text, C_YELLOW);
        widget_border(0, C_LINE);
        return 128 + (int)vector;
    }
    char status_text[24]; size_t status_length = 0;
    append_decimal(status_text, sizeof(status_text), &status_length, (unsigned)raw);
    status_text[status_length] = 0;
    widget_pair("EXIT", status_text, raw == 0 ? C_GREEN : C_YELLOW);
    widget_border(0, C_LINE);
    return (int)raw;
}

static int spawn_and_wait(const char *path, const char *argument, const char *redirect_path) {
    SpawnRequest request;
    int plain = string_equal(path, "/system/bin/fps");
    if (!spawn_process(path, argument, 0, &request)) return 1;

    int64_t status = wait_process(&request);
    if (!syscall_error(status) && ((uint64_t)status & (1ull << 63))) {
        capability_close(request.stdout_capability);
        int result = report_process_result(path, status, plain);
        if (!reap_process(&request)) terminal_write("process: reap failed", C_RED);
        return result;
    }
    int output_ok = emit_process_output(&request, redirect_path, plain);
    int result = output_ok ? report_process_result(path, status, plain) : 1;
    if (!reap_process(&request)) terminal_write("process: reap failed", C_RED);
    return result;
}

static int copy_trimmed_range(char *output, size_t capacity, const char *source,
                              size_t begin, size_t end) {
    while (begin < end && (source[begin] == ' ' || source[begin] == '\t')) ++begin;
    while (end > begin && (source[end - 1] == ' ' || source[end - 1] == '\t')) --end;
    size_t length = end - begin;
    if (!length || length >= capacity) return 0;
    memcpy(output, source + begin, length);
    output[length] = 0;
    return 1;
}

static int parse_process_command(const char *source, char *path, size_t path_capacity,
                                 char *argument, size_t argument_capacity) {
    char tokens[TOKEN_BYTES];
    char *argv[MAX_ARGS];
    size_t argc = tokenize(source, tokens, argv);
    if (!argc || (!string_equal(argv[0], "hello") && !string_equal(argv[0], "run"))) {
        terminal_write("pipeline: each stage must be 'hello' or 'run /system/bin/...'", C_RED);
        return 0;
    }
    const char *image = string_equal(argv[0], "hello")
        ? "/system/bin/hello"
        : (argc > 1 ? argv[1] : "");
    if (!*image || !string_starts(image, "/system/bin/") ||
        string_length(image) >= path_capacity) {
        terminal_write("pipeline: expected an executable in /system/bin", C_RED);
        return 0;
    }
    string_copy(path, path_capacity, image);
    size_t first_argument = string_equal(argv[0], "hello") ? 1 : 2;
    size_t length = 0;
    for (size_t index = first_argument; index < argc; ++index) {
        if (index > first_argument && length + 1 < argument_capacity) argument[length++] = ' ';
        append_text(argument, argument_capacity, &length, argv[index]);
    }
    argument[length] = 0;
    return 1;
}

static int execute_pipeline(const char *source, size_t pipe_at) {
    char left_source[COMMAND_BYTES];
    char right_source[COMMAND_BYTES];
    size_t source_length = string_length(source);
    if (!copy_trimmed_range(left_source, sizeof(left_source), source, 0, pipe_at) ||
        !copy_trimmed_range(right_source, sizeof(right_source), source, pipe_at + 1,
                            source_length)) {
        terminal_write("pipeline: expected two process commands", C_RED);
        return 2;
    }
    char left_path[96], left_argument[96], right_path[96], right_argument[96];
    if (!parse_process_command(left_source, left_path, sizeof(left_path),
                               left_argument, sizeof(left_argument)) ||
        !parse_process_command(right_source, right_path, sizeof(right_path),
                               right_argument, sizeof(right_argument))) return 2;

    SpawnRequest left;
    SpawnRequest right;
    if (!spawn_process(left_path, left_argument, 0, &left)) return 1;
    if (!spawn_process(right_path, right_argument, left.stdout_capability, &right)) {
        capability_close(left.stdout_capability);
        return 1;
    }
    capability_close(left.stdout_capability);

    int64_t left_status = wait_process(&left);
    int64_t right_status = wait_process(&right);
    int output_ok = emit_process_output(&right, 0, 0);
    int left_result = report_process_result(left_path, left_status, 0);
    int right_result = report_process_result(right_path, right_status, 0);
    int left_reaped = reap_process(&left);
    int right_reaped = reap_process(&right);
    if (!left_reaped || !right_reaped) {
        terminal_write("pipeline: process reap failed", C_RED);
        return 1;
    }
    if (!output_ok) return 1;
    if (left_result != 0) return left_result;
    return right_result;
}

static const char *calculation_cursor;
static int calculation_valid;

static void calculation_skip_space(void) {
    while (*calculation_cursor == ' ' || *calculation_cursor == '\t') ++calculation_cursor;
}

static int64_t calculation_expression(void);

static int64_t calculation_primary(void) {
    calculation_skip_space();
    int negative = 0;
    while (*calculation_cursor == '+' || *calculation_cursor == '-') {
        if (*calculation_cursor++ == '-') negative = !negative;
        calculation_skip_space();
    }
    int64_t value = 0;
    if (*calculation_cursor == '(') {
        ++calculation_cursor;
        value = calculation_expression();
        calculation_skip_space();
        if (*calculation_cursor != ')') calculation_valid = 0;
        else ++calculation_cursor;
    } else {
        int base = 10;
        if (calculation_cursor[0] == '0' &&
            (calculation_cursor[1] == 'x' || calculation_cursor[1] == 'X')) {
            base = 16; calculation_cursor += 2;
        }
        int digits = 0;
        while (1) {
            char byte = *calculation_cursor;
            int digit = byte >= '0' && byte <= '9' ? byte - '0'
                      : byte >= 'a' && byte <= 'f' ? byte - 'a' + 10
                      : byte >= 'A' && byte <= 'F' ? byte - 'A' + 10 : -1;
            if (digit < 0 || digit >= base) break;
            int64_t multiplied;
            if (__builtin_mul_overflow(value, (int64_t)base, &multiplied) ||
                __builtin_add_overflow(multiplied, (int64_t)digit, &value))
                calculation_valid = 0;
            ++calculation_cursor; digits = 1;
        }
        if (!digits) calculation_valid = 0;
    }
    if (negative) {
        int64_t negated;
        if (__builtin_sub_overflow((int64_t)0, value, &negated)) calculation_valid = 0;
        else value = negated;
    }
    return value;
}

static int64_t calculation_term(void) {
    int64_t value = calculation_primary();
    while (calculation_valid) {
        calculation_skip_space();
        char operation = *calculation_cursor;
        if (operation != '*' && operation != '/' && operation != '%') break;
        ++calculation_cursor;
        int64_t right = calculation_primary();
        int64_t result = 0;
        if (operation == '*') {
            if (__builtin_mul_overflow(value, right, &result)) calculation_valid = 0;
        } else if (!right || (value == INT64_MIN && right == -1)) {
            calculation_valid = 0;
        } else result = operation == '/' ? value / right : value % right;
        value = result;
    }
    return value;
}

static int64_t calculation_expression(void) {
    int64_t value = calculation_term();
    while (calculation_valid) {
        calculation_skip_space();
        char operation = *calculation_cursor;
        if (operation != '+' && operation != '-') break;
        ++calculation_cursor;
        int64_t right = calculation_term();
        int64_t result;
        int overflow = operation == '+' ? __builtin_add_overflow(value, right, &result)
                                        : __builtin_sub_overflow(value, right, &result);
        if (overflow) calculation_valid = 0;
        value = result;
    }
    return value;
}

static int calculate(const char *expression, int64_t *result) {
    calculation_cursor = expression;
    calculation_valid = 1;
    *result = calculation_expression();
    calculation_skip_space();
    return calculation_valid && !*calculation_cursor;
}

static int show_portfolio_showcase(void) {
    line_start = line_count = 0;
    widget_border("EMURU / LIVE SYSTEM", C_CYAN);
    widget_pair("ARCHITECTURE", "object-native x86_64 kernel", C_TEXT);
    widget_pair("ISOLATION", "ring-3 shell + capability-only authority", C_GREEN);
    widget_pair("GRAPHICS", "damage compositor -> fenced VirtIO-GPU", C_TEXT);
    widget_pair("STORAGE", "NVMe + encrypted COW ObjectFS", C_TEXT);
    widget_pair("DRIVERS", "validated WASM drivers with DMA/IRQ bounds", C_TEXT);
    widget_pair("SCHEDULER", "SMP per-CPU queues + fair compositor", C_TEXT);
    widget_border(0, C_LINE);
    terminal_write("Try: calc (4096 * 4096) / 8", C_BLUE);
    terminal_write("Try: edit /home/system/mit-demo.txt", C_BLUE);
    terminal_write("Try: CTRL-T to create a workspace, then toggle fps", C_BLUE);
    terminal_write("Every line above is backed by a running Emuru subsystem.", C_MUTED);
    return 0;
}

/* A short, factual presentation mode for recordings. It runs through the
 * same validated display-list path as emsh, without pretending to be a
 * security tool or a fake command interpreter. */
static int mit_showcase_input_pending(void) {
    uint8_t bytes[16];
    int64_t count = system_call(SYSCALL_INPUT_READ, boot.input_capability,
                                INPUT_EVENT_OP, RIGHT_0, bytes, sizeof(bytes),
                                boot.principal);
    return count > 0;
}

static void render_mit_showcase_frame(uint64_t elapsed_us, unsigned frame) {
    static const char *logo[] = {
        " EEEEE  M   M  U   U  RRRR   U   U ",
        " E      MM MM  U   U  R   R  U   U ",
        " EEEE   M M M  U   U  RRRR   U   U ",
        " E      M   M  U   U  R R    U   U ",
        " EEEEE  M   M   UUU   R  RR   UUU  "
    };
    static const char *signals[] = {
        "MEMORY     region-aware buddy + 128 TiB virtual address space",
        "SCHEDULER  SMP per-CPU execution + interrupt-return switching",
        "AUTHORITY  explicit capability tokens; no ambient privilege",
        "STORAGE    NVMe, GPT, encrypted COW ObjectFS",
        "DRIVERS    validated WASM contracts with bounded DMA and IRQs",
        "GRAPHICS   ring-3 display lists -> fenced VirtIO-GPU compositor"
    };
    RenderList list;
    render_reset(&list);
    render_clear(&list, 0x05070c);
    render_gradient(&list, 0, 0, boot.width, boot.height, 0x05070c, 0x0a1020);

    unsigned hue = (unsigned)(frame * 3) % 360u;
    uint32_t accent = hsv_to_rgb(hue, 190, 220);
    uint32_t accent_dim = hsv_to_rgb((hue + 38) % 360u, 170, 105);
    uint32_t scan = hsv_to_rgb((hue + 180) % 360u, 130, 80);
    int scan_y = (int)((elapsed_us / 14000ull) % boot.height);
    render_rect(&list, 0, scan_y, boot.width, 2, scan);
    render_rect(&list, 0, scan_y + 4, boot.width, 1, 0x18233a);
    for (unsigned index = 0; index < 9; ++index) {
        int x = (int)((index * 239u + frame * (3 + index)) % boot.width);
        int y = (int)((index * 137u + frame * (7 + index * 2)) % boot.height);
        render_rect(&list, x, y, 2 + (index & 1), 2 + (index & 1), accent_dim);
    }

    render_text_scaled(&list, 52, 42, accent_dim, "EMURU // LIVE KERNEL EXPLORATION", 1);
    render_text_scaled(&list, (int)boot.width - 320, 42, C_MUTED,
                       "15 SECOND SYSTEM TOUR", 1);
    render_rect(&list, 52, 82, boot.width > 104 ? boot.width - 104 : boot.width,
                2, accent_dim);

    unsigned logo_lines = elapsed_us < 2600000ull ? (unsigned)(elapsed_us / 520000ull) : 5;
    for (unsigned line = 0; line < logo_lines && line < 5; ++line)
        render_text_scaled(&list, 80, 132 + (int)line * 34, accent, logo[line], 1);
    if (elapsed_us > 1100000ull)
        render_text_scaled(&list, 82, 314, C_TEXT,
                           "an object-native operating system for high-performance compute", 1);

    if (elapsed_us > 3000000ull) {
        unsigned visible = (unsigned)((elapsed_us - 3000000ull) / 700000ull) + 1;
        if (visible > 6) visible = 6;
        int panel_x = 80, panel_y = 390;
        render_rect(&list, panel_x - 18, panel_y - 18,
                    boot.width > 160 ? boot.width - 160 : boot.width, 270, 0x0a1120);
        render_rect(&list, panel_x - 18, panel_y - 18,
                    boot.width > 160 ? boot.width - 160 : boot.width, 2, accent_dim);
        for (unsigned index = 0; index < visible; ++index) {
            render_rect(&list, panel_x, panel_y + (int)index * 38, 12, 12,
                        index == visible - 1 ? accent : C_GREEN);
            render_text_scaled(&list, panel_x + 30, panel_y - 5 + (int)index * 38,
                               C_TEXT, signals[index], 1);
        }
    }

    if (elapsed_us > 8200000ull) {
        unsigned progress = (unsigned)((elapsed_us - 8200000ull) / 68000ull);
        if (progress > 100) progress = 100;
        int meter_y = (int)boot.height - 154;
        int meter_width = boot.width > 160 ? (int)boot.width - 160 : (int)boot.width;
        render_text_scaled(&list, 80, meter_y - 42, C_MUTED,
                           "SYSTEM INTEGRITY / MEASURED, EXPLICIT, COMPOSABLE", 1);
        render_rect(&list, 80, meter_y, (unsigned)meter_width, 18, 0x111a2c);
        render_rect(&list, 80, meter_y, (unsigned)(meter_width * (int)progress / 100),
                    18, accent);
        if (elapsed_us > 11200000ull) {
            render_text_scaled(&list, 80, meter_y + 48, C_GREEN,
                               "EMURU READY  //  RING-3 SHELL ONLINE", 1);
            render_text_scaled(&list, 80, meter_y + 84, C_MUTED,
                               "any key returns to emsh", 1);
        }
    }
    (void)render_submit(&list);
}

static int run_mit_showcase(void) {
    const uint64_t duration_us = 15000000ull;
    const uint64_t frame_us = 50000ull; /* 20 Hz: smooth and bounded on UTM. */
    uint64_t cycles_per_us = fps_telemetry.cycles_per_us ? fps_telemetry.cycles_per_us : 1;
    uint64_t started = read_tsc();
    uint64_t deadline = started + duration_us * cycles_per_us;
    uint64_t next = started;
    unsigned frame = 0;
    while (read_tsc() < deadline) {
        uint64_t now = read_tsc();
        render_mit_showcase_frame((now - started) / cycles_per_us, frame++);
        if (mit_showcase_input_pending()) break;
        next += frame_us * cycles_per_us;
        while (read_tsc() < next) {
            if (mit_showcase_input_pending()) goto complete;
            __asm__ volatile("pause");
        }
    }
complete:
    first_frame = 1;
    cell_buffer_valid = 0;
    terminal_write("MIT showcase complete — returning to emsh.", C_CYAN);
    return 0;
}

static int execute_command(const char *source) {
    char command_source[COMMAND_BYTES];
    char redirect_source[COMMAND_BYTES];
    const char *redirect_path = 0;
    size_t redirect_at = (size_t)-1;
    size_t pipe_at = (size_t)-1;
    for (size_t i = 0, quote = 0; source[i]; ++i) {
        if ((source[i] == '\'' || source[i] == '"') && (!quote || quote == (size_t)source[i]))
            quote = quote ? 0 : (size_t)source[i];
        if (!quote && source[i] == '>') {
            if (redirect_at != (size_t)-1 || source[i + 1] == '>') {
                terminal_write("emsh: exactly one truncating '>' redirection is supported", C_RED);
                return 2;
            }
            redirect_at = i;
        }
        if (!quote && source[i] == '|') {
            if (pipe_at != (size_t)-1) {
                terminal_write("pipeline: exactly two stages are supported", C_RED);
                return 2;
            }
            pipe_at = i;
        }
        if (!quote && source[i] == '<') {
            terminal_write("emsh: input redirection is not available yet", C_YELLOW);
            return 2;
        }
    }
    if (pipe_at != (size_t)-1) {
        if (redirect_at != (size_t)-1) {
            terminal_write("pipeline: final output redirection is not available yet", C_YELLOW);
            return 2;
        }
        return execute_pipeline(source, pipe_at);
    }
    if (redirect_at != (size_t)-1) {
        size_t command_length = redirect_at;
        while (command_length && (source[command_length - 1] == ' ' ||
                                  source[command_length - 1] == '\t')) --command_length;
        if (!command_length || command_length >= sizeof(command_source)) {
            terminal_write("redirect: missing command", C_RED);
            return 2;
        }
        memcpy(command_source, source, command_length);
        command_source[command_length] = 0;

        char redirect_tokens[TOKEN_BYTES];
        char *redirect_argv[MAX_ARGS];
        size_t redirect_argc = tokenize(source + redirect_at + 1,
                                        redirect_tokens, redirect_argv);
        if (redirect_argc != 1 || !redirect_argv[0][0] ||
            string_length(redirect_argv[0]) >= sizeof(redirect_source)) {
            terminal_write("redirect: expected one output path", C_RED);
            return 2;
        }
        string_copy(redirect_source, sizeof(redirect_source), redirect_argv[0]);
        redirect_path = redirect_source;
        source = command_source;
    }
    char tokens[TOKEN_BYTES];
    char *argv[MAX_ARGS];
    size_t argc = tokenize(source, tokens, argv);
    if (!argc) return 0;
    char *equals = argv[0];
    while (*equals && *equals != '=') ++equals;
    if (*equals == '=' && argc == 1) {
        *equals = 0;
        return environment_set(argv[0], equals + 1) ? 0 : 1;
    }
    if (string_equal(argv[0], "help")) {
        widget_border("emsh commands", C_CYAN);
        widget_pair("SYSTEM", "status objects drivers fs memory cpus uptime", C_TEXT);
        widget_pair("SHELL", "echo printf pwd cd ls cat head wc grep cp hexdump", C_TEXT);
        widget_pair("CREATE", "edit|nano|vi <path>    CTRL-S save / CTRL-Q close", C_GREEN);
        widget_pair("COMPUTE", "calc <checked integer expression>", C_TEXT);
        widget_pair("WORKSPACE", "CTRL-T new / CTRL-arrow switch / tab title", C_TEXT);
        widget_pair("SESSION", "whoami version exit", C_TEXT);
        widget_pair("PROCESS", "run /system/bin/... [args] [> /absolute/file]", C_TEXT);
        widget_pair("GRAPHICS", "fps / perf / zoom / font / shader stars|waves|aurora", C_TEXT);
        widget_pair("PIPE", "hello text | run /system/bin/upper", C_TEXT);
        widget_pair("AUTHORITY", "ark <operation>    try: ark help", C_GREEN);
        widget_pair("GRAMMAR", "quotes escapes $VARS assignments ; && ||", C_MUTED);
        widget_pair("PORTFOLIO", "showcase [mit]", C_CYAN);
        widget_border(0, C_LINE);
        return 0;
    }
    if (string_equal(argv[0], "perf")) {
        shell_performance_report();
        return 0;
    }
    if (string_equal(argv[0], "clear")) { line_start = line_count = 0; return 0; }
    if (string_equal(argv[0], "echo")) {
        char buffer[LINE_BYTES]; size_t length = 0;
        for (size_t i = 1; i < argc; ++i) {
            if (i > 1 && length + 1 < sizeof(buffer)) buffer[length++] = ' ';
            append_text(buffer, sizeof(buffer), &length, argv[i]);
        }
        buffer[length] = 0;
        if (redirect_path) {
            uint64_t file = file_open(redirect_path, OPEN_WRITE | OPEN_CREATE | OPEN_TRUNCATE);
            if (!file) { terminal_write_pair("echo: cannot create: ", redirect_path, C_RED); return 1; }
            int64_t written = file_transfer(file, FS_WRITE_OP, FILE_WRITE_RIGHT, 0,
                                            buffer, length);
            capability_close(file);
            if (written < 0 || (size_t)written != length) {
                terminal_write_pair("echo: write failed: ", redirect_path, C_RED); return 1;
            }
            return 0;
        }
        terminal_write(buffer, C_TEXT); return 0;
    }
    if (string_equal(argv[0], "printf")) {
        if (redirect_path) {
            terminal_write("printf: builtin redirection is not available yet", C_RED);
            return 2;
        }
        if (argc < 2) return 0;
        char output[LINE_BYTES]; size_t used = 0, argument = 2;
        const char *format = argv[1];
        for (size_t i = 0; format[i] && used + 1 < sizeof(output); ++i) {
            if (format[i] == '\\' && format[i + 1]) {
                char escaped = format[++i];
                output[used++] = escaped == 'n' ? '\n' : escaped == 't' ? '\t' :
                                 escaped == 'r' ? '\r' : escaped;
            } else if (format[i] == '%' && format[i + 1] == '%') {
                output[used++] = '%'; ++i;
            } else if (format[i] == '%' && format[i + 1] == 's') {
                if (argument < argc) append_text(output, sizeof(output), &used, argv[argument++]);
                ++i;
            } else output[used++] = format[i];
        }
        output[used] = 0;
        terminal_write_n(output, used, C_TEXT);
        return 0;
    }
    if (string_equal(argv[0], "true")) return 0;
    if (string_equal(argv[0], "false")) return 1;
    if (string_equal(argv[0], "which")) {
        if (argc != 2) { terminal_write("which: expected one command", C_RED); return 2; }
        for (size_t i = 0; i < sizeof(builtin_names) / sizeof(builtin_names[0]); ++i) {
            if (string_equal(argv[1], builtin_names[i])) {
                terminal_write_pair(argv[1], ": emsh builtin", C_CYAN);
                return 0;
            }
        }
        char path[128]; size_t length = 0;
        if (argv[1][0] == '/') append_text(path, sizeof(path), &length, argv[1]);
        else {
            append_text(path, sizeof(path), &length, "/system/bin/");
            append_text(path, sizeof(path), &length, argv[1]);
        }
        path[length] = 0;
        uint64_t file = file_open(path, OPEN_READ);
        if (!file) return 1;
        capability_close(file); terminal_write(path, C_GREEN); return 0;
    }
    if (string_equal(argv[0], "tabs") || string_equal(argv[0], "tab")) {
        if (string_equal(argv[0], "tab") && argc >= 3 && string_equal(argv[1], "title")) {
            char title[TAB_TITLE_BYTES]; size_t length = 0;
            for (size_t index = 2; index < argc; ++index) {
                if (index > 2 && length + 1 < sizeof(title)) title[length++] = ' ';
                append_text(title, sizeof(title), &length, argv[index]);
            }
            title[length] = 0;
            if (!length || length >= TAB_TITLE_BYTES - 1) {
                terminal_write("tab title: use 1-22 characters", C_RED);
                return 2;
            }
            string_copy(tabs[active_tab].title, sizeof(tabs[active_tab].title), title);
            first_frame = 1;
            return 0;
        }
        if (string_equal(argv[0], "tab") && argc == 2) {
            size_t number = 0;
            for (size_t i = 0; argv[1][i]; ++i) {
                if (argv[1][i] < '0' || argv[1][i] > '9') { number = 0; break; }
                number = number * 10 + (size_t)(argv[1][i] - '0');
            }
            if (number && number <= tab_count) {
                switch_tab(number - 1);
                return 0;
            }
        }
        if (string_equal(argv[0], "tab") && argc == 2 && string_equal(argv[1], "new")) {
            create_tab();
            return 0;
        }
        widget_border("terminal workspaces", C_CYAN);
        for (size_t index = 0; index < tab_count; ++index) {
            char label[40]; size_t length = 0;
            label[length++] = index == active_tab ? '*' : ' ';
            label[length++] = ' ';
            append_integer(label, sizeof(label), &length, (int64_t)(index + 1));
            label[length++] = ' ';
            append_text(label, sizeof(label), &length, tabs[index].title);
            label[length] = 0;
            widget_pair(label, "interactive session", C_TEXT);
        }
        widget_border(0, C_LINE);
        return 0;
    }
    if (string_equal(argv[0], "font")) {
        if (argc != 2) { terminal_write("font: regular, display, or italic", C_RED); return 2; }
        if (string_equal(argv[1], "regular")) active_font = 0;
        else if (string_equal(argv[1], "display")) active_font = 1;
        else if (string_equal(argv[1], "italic")) active_font = 2;
        else { terminal_write("font: unknown face", C_RED); return 2; }
        first_frame = 1; cell_buffer_valid = 0;
        return 0;
    }
    if (string_equal(argv[0], "zoom")) {
        if (argc != 2 || !(string_equal(argv[1], "+") || string_equal(argv[1], "-"))) {
            terminal_write("zoom: expected + or -", C_RED); return 2;
        }
        change_font_scale(argv[1][0] == '+' ? 1 : -1);
        return 0;
    }
    if (string_equal(argv[0], "shader")) {
        if (argc < 2 || argc > 3) {
            terminal_write("shader: stars [palette], waves, aurora, grid, auto, or off", C_RED);
            return 2;
        }
        if (string_equal(argv[1], "off") && argc == 2) background_shader = 0;
        else if (string_equal(argv[1], "stars") || string_equal(argv[1], "auto")) {
            background_shader = 1;
            star_auto_cycle = string_equal(argv[1], "auto") || argc == 2;
            if (argc == 3) {
                unsigned palette;
                if (string_equal(argv[2], "aurora")) palette = 0;
                else if (string_equal(argv[2], "rose")) palette = 1;
                else if (string_equal(argv[2], "ice")) palette = 2;
                else if (string_equal(argv[2], "ember")) palette = 3;
                else { terminal_write("shader: unknown star palette", C_RED); return 2; }
                star_auto_cycle = 0;
                begin_star_transition(palette);
            } else if (string_equal(argv[1], "auto")) {
                begin_star_transition((star_palette_index + 1) % 4);
            }
        }
        else if (string_equal(argv[1], "grid") && argc == 2) background_shader = 2;
        else if (string_equal(argv[1], "waves") && argc == 2) background_shader = 3;
        else if (string_equal(argv[1], "aurora") && argc == 2) background_shader = 4;
        else { terminal_write("shader: unknown background", C_RED); return 2; }
        first_frame = 1; cell_buffer_valid = 0;
        return 0;
    }
    if (string_equal(argv[0], "edit") || string_equal(argv[0], "nano") ||
        string_equal(argv[0], "vi")) {
        if (argc != 2) { terminal_write("edit: expected one ObjectFS path", C_RED); return 2; }
        return open_editor(argv[1]);
    }
    if (string_equal(argv[0], "calc")) {
        if (argc < 2) { terminal_write("calc: expected an integer expression", C_RED); return 2; }
        char expression[COMMAND_BYTES]; size_t expression_length = 0;
        for (size_t i = 1; i < argc; ++i) {
            if (i > 1 && expression_length + 1 < sizeof(expression))
                expression[expression_length++] = ' ';
            append_text(expression, sizeof(expression), &expression_length, argv[i]);
        }
        expression[expression_length] = 0;
        int64_t result;
        if (!calculate(expression, &result)) {
            terminal_write("calc: invalid expression, divide by zero, or signed overflow", C_RED);
            return 2;
        }
        char output[LINE_BYTES]; size_t length = 0;
        append_text(output, sizeof(output), &length, "= ");
        append_integer(output, sizeof(output), &length, result);
        output[length] = 0;
        terminal_write(output, C_GREEN);
        return 0;
    }
    if (string_equal(argv[0], "showcase") || string_equal(argv[0], "fetch") ||
        string_equal(argv[0], "neofetch")) {
        if (argc == 2 && string_equal(argv[1], "mit")) return run_mit_showcase();
        if (argc != 1) {
            terminal_write("showcase: expected no argument or 'mit'", C_RED);
            return 2;
        }
        return show_portfolio_showcase();
    }
    if (string_equal(argv[0], "status")) return ark_request_named("status", "system status");
    if (string_equal(argv[0], "ark")) {
        char request[256]; size_t length = 0;
        for (size_t i = 1; i < argc; ++i) {
            if (i > 1 && length + 1 < sizeof(request)) request[length++] = ' ';
            append_text(request, sizeof(request), &length, argv[i]);
        }
        request[length] = 0; return ark_request_named(request, "ark authority");
    }
    if (string_equal(argv[0], "trace")) {
        if (argc != 3 || !string_equal(argv[1], "export")) {
            terminal_write("usage: trace export /absolute/path.bin", C_YELLOW);
            return 2;
        }
        char path[128];
        if (!normalize_path(argv[2], path, sizeof(path))) {
            terminal_write("trace: invalid absolute path", C_RED);
            return 2;
        }
        return trace_export(path);
    }
    if (string_equal(argv[0], "pwd")) { terminal_write(working_directory, C_TEXT); return 0; }
    if (string_equal(argv[0], "cd")) {
        const char *path = argc > 1 ? argv[1] : environment_get("HOME");
        char resolved[128];
        if (!normalize_path(path, resolved, sizeof(resolved))) {
            terminal_write_pair("cd: invalid path: ", path, C_RED); return 1;
        }
        if (namespace_call(resolved, FS_IS_DIRECTORY_OP, ROOT_LIST_RIGHT, 0, 0) == 1) {
            string_copy(working_directory, sizeof(working_directory), resolved); return 0;
        }
        terminal_write_pair("cd: not a directory: ", resolved, C_RED); return 1;
    }
    if (string_equal(argv[0], "mkdir")) {
        if (argc != 2) { terminal_write("mkdir: expected one path", C_RED); return 2; }
        char resolved[128];
        if (!normalize_path(argv[1], resolved, sizeof(resolved)) ||
            namespace_call(resolved, FS_MKDIR_OP, ROOT_CREATE_RIGHT, 0, 0) < 0) {
            terminal_write_pair("mkdir: cannot create: ", argv[1], C_RED); return 1;
        }
        return 0;
    }
    if (string_equal(argv[0], "touch")) {
        if (argc != 2) { terminal_write("touch: expected one path", C_RED); return 2; }
        char resolved[128];
        if (!normalize_path(argv[1], resolved, sizeof(resolved))) {
            terminal_write_pair("touch: invalid path: ", argv[1], C_RED); return 1;
        }
        uint64_t file = file_open(resolved, OPEN_WRITE | OPEN_CREATE);
        if (!file) { terminal_write_pair("touch: cannot create: ", resolved, C_RED); return 1; }
        capability_close(file);
        return 0;
    }
    if (string_equal(argv[0], "test") || string_equal(argv[0], "[")) {
        size_t end = argc;
        if (string_equal(argv[0], "[")) {
            if (argc < 2 || !string_equal(argv[argc - 1], "]")) return 2;
            --end;
        }
        if (end == 2) return argv[1][0] ? 0 : 1;
        if (end == 3 && (string_equal(argv[1], "-n") || string_equal(argv[1], "-z"))) {
            int nonempty = argv[2][0] != 0;
            return string_equal(argv[1], "-n") ? !nonempty : nonempty;
        }
        if (end == 3 && (string_equal(argv[1], "-e") || string_equal(argv[1], "-f") ||
                         string_equal(argv[1], "-d"))) {
            char resolved[128];
            if (!normalize_path(argv[2], resolved, sizeof(resolved))) return 1;
            int directory = namespace_call(resolved, FS_IS_DIRECTORY_OP,
                                           ROOT_LIST_RIGHT, 0, 0) == 1;
            if (string_equal(argv[1], "-d")) return directory ? 0 : 1;
            uint64_t file = directory ? 0 : file_open(resolved, OPEN_READ);
            if (file) capability_close(file);
            return string_equal(argv[1], "-f") ? (file ? 0 : 1) :
                   (directory || file ? 0 : 1);
        }
        if (end == 4 && (string_equal(argv[2], "=") || string_equal(argv[2], "==") ||
                         string_equal(argv[2], "!="))) {
            int equal = string_equal(argv[1], argv[3]);
            return string_equal(argv[2], "!=") ? equal : !equal;
        }
        terminal_write("test: supported: STRING, -n, -z, -e, -f, -d, =, !=", C_RED);
        return 2;
    }
    if (string_equal(argv[0], "ls")) {
        char resolved[128];
        const char *path = argc > 1 ? argv[1] : working_directory;
        if (!normalize_path(path, resolved, sizeof(resolved))) {
            terminal_write_pair("ls: invalid path: ", path, C_RED); return 1;
        }
        int64_t bytes = namespace_call(resolved, FS_LIST_OP, ROOT_LIST_RIGHT,
                                       directory_bytes, sizeof(directory_bytes));
        if (bytes < 0 || (size_t)bytes % sizeof(DirectoryRecord)) {
            terminal_write_pair("ls: cannot list: ", resolved, C_RED); return 1;
        }
        size_t count = (size_t)bytes / sizeof(DirectoryRecord);
        for (size_t index = 0; index < count; ++index) {
            DirectoryRecord *record = (DirectoryRecord *)(directory_bytes + index * sizeof(*record));
            if (!record->name_length || record->name_length > sizeof(record->name)) continue;
            char entry[LINE_BYTES]; size_t length = 0;
            append_text(entry, sizeof(entry), &length, record->kind == 1 ? "d  " : "f  ");
            size_t copy = record->name_length;
            if (copy > sizeof(entry) - length - 2) copy = sizeof(entry) - length - 2;
            memcpy(entry + length, record->name, copy); length += copy;
            if (record->kind == 1 && length + 1 < sizeof(entry)) entry[length++] = '/';
            entry[length] = 0;
            terminal_write(entry, record->kind == 1 ? C_CYAN : C_TEXT);
        }
        return 0;
    }
    if (string_equal(argv[0], "cat")) {
        if (redirect_path) {
            terminal_write("cat: output redirection is currently reserved for child processes", C_RED);
            return 2;
        }
        if (argc != 2 || argv[1][0] != '/') {
            terminal_write("cat: expected one absolute ObjectFS path", C_RED);
            return 2;
        }
        uint64_t file = file_open(argv[1], OPEN_READ);
        if (!file) {
            terminal_write_pair("cat: cannot open: ", argv[1], C_RED);
            return 1;
        }
        char bytes[512];
        uint64_t offset = 0;
        for (;;) {
            int64_t count = file_transfer(file, FS_READ_OP, FILE_READ_RIGHT,
                                          offset, bytes, sizeof(bytes));
            if (count < 0) {
                capability_close(file);
                terminal_write_pair("cat: read failed: ", argv[1], C_RED);
                return 1;
            }
            if (!count) break;
            terminal_write_n(bytes, (size_t)count, C_TEXT);
            offset += (uint64_t)count;
            if ((size_t)count < sizeof(bytes)) break;
        }
        capability_close(file);
        return 0;
    }
    if (string_equal(argv[0], "cp")) {
        if (argc != 3) { terminal_write("cp: expected SOURCE DESTINATION", C_RED); return 2; }
        char destination[128];
        if (!normalize_path(argv[2], destination, sizeof(destination))) {
            terminal_write("cp: invalid destination", C_RED); return 1;
        }
        uint64_t source = resolve_and_open(argv[1], OPEN_READ);
        if (!source) { terminal_write_pair("cp: cannot open: ", argv[1], C_RED); return 1; }
        uint64_t output = file_open(destination, OPEN_WRITE | OPEN_CREATE | OPEN_TRUNCATE);
        if (!output) { capability_close(source); terminal_write_pair("cp: cannot create: ", destination, C_RED); return 1; }
        uint64_t offset = 0; int status = 0;
        for (;;) {
            int64_t count = file_transfer(source, FS_READ_OP, FILE_READ_RIGHT,
                                          offset, directory_bytes, sizeof(directory_bytes));
            if (count < 0) { status = 1; break; }
            if (!count) break;
            int64_t written = file_transfer(output, FS_WRITE_OP, FILE_WRITE_RIGHT,
                                            offset, directory_bytes, (size_t)count);
            if (written != count) { status = 1; break; }
            offset += (uint64_t)count;
        }
        capability_close(output); capability_close(source);
        if (status) terminal_write("cp: transfer failed", C_RED);
        return status;
    }
    if (string_equal(argv[0], "grep")) {
        if (argc != 3) { terminal_write("grep: expected PATTERN PATH", C_RED); return 2; }
        uint64_t file = resolve_and_open(argv[2], OPEN_READ);
        if (!file) { terminal_write_pair("grep: cannot open: ", argv[2], C_RED); return 1; }
        char chunk[512], line[LINE_BYTES]; size_t line_length = 0;
        uint64_t offset = 0; int matched = 0;
        for (;;) {
            int64_t count = file_transfer(file, FS_READ_OP, FILE_READ_RIGHT,
                                          offset, chunk, sizeof(chunk));
            if (count < 0) { capability_close(file); return 2; }
            if (!count) break;
            for (int64_t i = 0; i < count; ++i) {
                if (chunk[i] == '\n') {
                    line[line_length] = 0;
                    if (string_contains(line, argv[1])) { terminal_write(line, C_TEXT); matched = 1; }
                    line_length = 0;
                } else if (line_length + 1 < sizeof(line)) line[line_length++] = chunk[i];
            }
            offset += (uint64_t)count;
        }
        if (line_length) {
            line[line_length] = 0;
            if (string_contains(line, argv[1])) { terminal_write(line, C_TEXT); matched = 1; }
        }
        capability_close(file); return matched ? 0 : 1;
    }
    if (string_equal(argv[0], "hexdump")) {
        if (argc != 2) { terminal_write("hexdump: expected PATH", C_RED); return 2; }
        uint64_t file = resolve_and_open(argv[1], OPEN_READ);
        if (!file) { terminal_write_pair("hexdump: cannot open: ", argv[1], C_RED); return 1; }
        uint8_t bytes[256];
        int64_t count = file_transfer(file, FS_READ_OP, FILE_READ_RIGHT, 0,
                                      bytes, sizeof(bytes));
        capability_close(file);
        if (count < 0) return 1;
        static const char hex[] = "0123456789abcdef";
        for (size_t row = 0; row < (size_t)count; row += 16) {
            char output[LINE_BYTES]; size_t length = 0;
            for (int shift = 12; shift >= 0; shift -= 4)
                output[length++] = hex[(row >> shift) & 0xf];
            output[length++] = ' '; output[length++] = ' ';
            for (size_t column = 0; column < 16; ++column) {
                if (row + column < (size_t)count) {
                    uint8_t value = bytes[row + column];
                    output[length++] = hex[value >> 4]; output[length++] = hex[value & 0xf];
                } else { output[length++] = ' '; output[length++] = ' '; }
                output[length++] = ' ';
            }
            output[length++] = ' ';
            for (size_t column = 0; column < 16 && row + column < (size_t)count; ++column) {
                uint8_t value = bytes[row + column];
                output[length++] = value >= 32 && value < 127 ? (char)value : '.';
            }
            output[length] = 0; terminal_write(output, C_MUTED);
        }
        return 0;
    }
    if (string_equal(argv[0], "head") || string_equal(argv[0], "wc")) {
        if (redirect_path) {
            terminal_write("head/wc: builtin redirection is not available yet", C_RED);
            return 2;
        }
        size_t wanted_lines = 10, path_index = 1;
        if (string_equal(argv[0], "head") && argc == 4 && string_equal(argv[1], "-n")) {
            wanted_lines = 0;
            for (size_t i = 0; argv[2][i]; ++i) {
                if (argv[2][i] < '0' || argv[2][i] > '9' || wanted_lines > 1000) {
                    terminal_write("head: invalid line count", C_RED); return 2;
                }
                wanted_lines = wanted_lines * 10 + (size_t)(argv[2][i] - '0');
            }
            path_index = 3;
        }
        if (path_index >= argc || path_index + 1 != argc) {
            terminal_write(string_equal(argv[0], "head") ?
                           "head: expected [-n COUNT] PATH" : "wc: expected PATH", C_RED);
            return 2;
        }
        uint64_t file = resolve_and_open(argv[path_index], OPEN_READ);
        if (!file) { terminal_write_pair("file: cannot open: ", argv[path_index], C_RED); return 1; }
        char bytes[512]; uint64_t offset = 0, byte_count = 0, line_counted = 0, words = 0;
        int in_word = 0;
        int done = string_equal(argv[0], "head") && wanted_lines == 0;
        while (!done) {
            int64_t count = file_transfer(file, FS_READ_OP, FILE_READ_RIGHT,
                                          offset, bytes, sizeof(bytes));
            if (count < 0) { capability_close(file); terminal_write("file: read failed", C_RED); return 1; }
            if (!count) break;
            size_t printable = (size_t)count;
            for (size_t i = 0; i < (size_t)count; ++i) {
                int space = bytes[i] == ' ' || bytes[i] == '\t' || bytes[i] == '\n' || bytes[i] == '\r';
                if (!space && !in_word) { ++words; in_word = 1; }
                if (space) in_word = 0;
                if (bytes[i] == '\n' && ++line_counted >= wanted_lines &&
                    string_equal(argv[0], "head")) { printable = i + 1; done = 1; break; }
            }
            if (string_equal(argv[0], "head") && printable) terminal_write_n(bytes, printable, C_TEXT);
            byte_count += (uint64_t)count; offset += (uint64_t)count;
            if ((size_t)count < sizeof(bytes)) break;
        }
        capability_close(file);
        if (string_equal(argv[0], "wc")) {
            char output[LINE_BYTES]; size_t length = 0;
            append_integer(output, sizeof(output), &length, (int64_t)line_counted);
            if (length + 1 < sizeof(output)) output[length++] = ' ';
            append_integer(output, sizeof(output), &length, (int64_t)words);
            if (length + 1 < sizeof(output)) output[length++] = ' ';
            append_integer(output, sizeof(output), &length, (int64_t)byte_count);
            if (length + 1 < sizeof(output)) output[length++] = ' ';
            append_text(output, sizeof(output), &length, argv[path_index]); output[length] = 0;
            terminal_write(output, C_TEXT);
        }
        return 0;
    }
    if (string_equal(argv[0], "history")) {
        for (size_t i = 0; i < history_count; ++i) terminal_write(history[i], C_MUTED);
        return 0;
    }
    if (string_equal(argv[0], "export")) {
        if (argc < 2) { terminal_write("export: expected NAME=VALUE", C_RED); return 1; }
        char *split = argv[1]; while (*split && *split != '=') ++split;
        if (*split != '=') { terminal_write("export: expected NAME=VALUE", C_RED); return 1; }
        *split = 0; return environment_set(argv[1], split + 1) ? 0 : 1;
    }
    if (string_equal(argv[0], "unset")) {
        if (argc > 1) environment_unset(argv[1]); return 0;
    }
    if (string_equal(argv[0], "env")) {
        for (size_t i = 0; i < ENV_COUNT; ++i) if (environment[i].used) {
            char buffer[LINE_BYTES]; size_t length = 0;
            append_text(buffer, sizeof(buffer), &length, environment[i].key);
            if (length + 1 < sizeof(buffer)) buffer[length++] = '=';
            append_text(buffer, sizeof(buffer), &length, environment[i].value);
            buffer[length] = 0; terminal_write(buffer, C_MUTED);
        }
        return 0;
    }
    if (string_equal(argv[0], "whoami")) return ark_request_named("inspect principal", "session identity");
    if (string_equal(argv[0], "version")) { terminal_write("Emuru emsh 0.3 / ELF64 ring-3", C_CYAN); return 0; }
    // source / . : execute a script in the current shell
    if (string_equal(argv[0], "source") || string_equal(argv[0], ".")) {
        if (argc < 2) { terminal_write("source: expected path", C_RED); return 1; }
        uint64_t file = resolve_and_open(argv[1], OPEN_READ);
        if (!file) { terminal_write_pair("source: cannot open: ", argv[1], C_RED); return 1; }
        return execute_script_from_capability(file);
    }
    // sh: run a shell script (in current session); shorthand for source
    if (string_equal(argv[0], "sh")) {
        if (argc < 2) { terminal_write("sh: expected path", C_RED); return 1; }
        uint64_t file = resolve_and_open(argv[1], OPEN_READ);
        if (!file) { terminal_write_pair("sh: cannot open: ", argv[1], C_RED); return 1; }
        return execute_script_from_capability(file);
    }
    if (string_equal(argv[0], "objects"))
        return ark_request_named("inspect authority", "object authority");
    if (string_equal(argv[0], "drivers"))
        return ark_request_named("inspect drivers", "driver runtime");
    if (string_equal(argv[0], "fs"))
        return ark_request_named("inspect storage", "object storage");
    if (string_equal(argv[0], "memory"))
        return ark_request_named("inspect memory", "physical memory");
    if (string_equal(argv[0], "cpus"))
        return ark_request_named("inspect cpus", "cpu topology");
    if (string_equal(argv[0], "uptime"))
        return ark_request_named("inspect uptime", "kernel uptime");
    if (string_equal(argv[0], "fps")) {
        fps_overlay = !fps_overlay;
        if (fps_overlay && !refresh_fps_telemetry()) {
            fps_overlay = 0;
            terminal_write("fps: GPU telemetry unavailable", C_RED);
            return 1;
        }
        first_frame = 1;
        return 0;
    }
    if (string_equal(argv[0], "play") || string_equal(argv[0], "view")) {
        if (argc != 2) {
            terminal_write("media: expected one path below /data", C_RED);
            return 2;
        }
        char path[128];
        if (!normalize_path(argv[1], path, sizeof(path)) ||
            !string_starts(path, "/data/")) {
            terminal_write("media: access is confined to /data", C_RED);
            return 2;
        }
        return spawn_and_wait("/system/bin/media", path, redirect_path);
    }
    if (string_equal(argv[0], "hello") || string_equal(argv[0], "run")) {
        const char *path = string_equal(argv[0], "hello")
            ? "/system/bin/hello"
            : (argc > 1 ? argv[1] : "");
        size_t first_argument = string_equal(argv[0], "run") ? 2 : 1;
        char argument[96]; size_t length = 0;
        for (size_t index = first_argument; index < argc; ++index) {
            if (index > first_argument && length + 1 < sizeof(argument)) argument[length++] = ' ';
            append_text(argument, sizeof(argument), &length, argv[index]);
        }
        argument[length] = 0;
        if (!*path) {
            terminal_write("run: expected an absolute executable path", C_RED);
            return 2;
        }
        if (redirect_path && redirect_path[0] != '/') {
            terminal_write("redirect: target must be an absolute ObjectFS path", C_RED);
            return 2;
        }
        return spawn_and_wait(path, argument, redirect_path);
    }
    if (redirect_path) {
        terminal_write("redirect: only external processes expose a pipe-backed stdout", C_RED);
        return 2;
    }
    if (string_equal(argv[0], "exit")) process_exit(0);
    terminal_write_pair("emsh: command not found: ", argv[0], C_RED);
    return 127;
}

static void execute_line(const char *line) {
    static uint64_t command_sequence;
    size_t start = 0, index = 0; char quote = 0; int run = 1; int next_rule = 0;
    while (1) {
        char byte = line[index];
        if ((byte == '\'' || byte == '"') && (!quote || quote == byte)) quote = quote ? 0 : byte;
        int delimiter = !quote && (byte == ';' || !byte ||
                        (byte == '&' && line[index + 1] == '&') ||
                        (byte == '|' && line[index + 1] == '|'));
        if (!delimiter) { ++index; continue; }
        char segment[COMMAND_BYTES]; size_t length = index - start;
        while (length && (line[start] == ' ' || line[start] == '\t')) { ++start; --length; }
        while (length && (line[start + length - 1] == ' ' || line[start + length - 1] == '\t')) --length;
        if (length >= sizeof(segment)) length = sizeof(segment) - 1;
        memcpy(segment, line + start, length); segment[length] = 0;
        if (length && run) {
            uint64_t command_id = ++command_sequence;
            (void)system_call(SYSCALL_TRACE_CONTROL, boot.ark_capability,
                              TRACE_MARK_BEGIN_OP, TRACE_MARK_RIGHT,
                              (void *)command_id, 0, boot.principal);
            last_status = execute_command(segment);
            (void)system_call(SYSCALL_TRACE_CONTROL, boot.ark_capability,
                              TRACE_MARK_END_OP, TRACE_MARK_RIGHT,
                              (void *)command_id, 0, boot.principal);
        }
        int current_rule = 0;
        if (byte == '&') current_rule = 1;
        else if (byte == '|') current_rule = 2;
        if (!byte) break;
        index += current_rule ? 2 : 1;
        start = index;
        next_rule = current_rule;
        run = next_rule == 1 ? last_status == 0 : next_rule == 2 ? last_status != 0 : 1;
    }
}

static void history_load(size_t index) {
    if (index >= history_count) { edit_length = edit_cursor = 0; edit[0] = 0; return; }
    string_copy(edit, sizeof(edit), history[index]);
    edit_length = edit_cursor = string_length(edit);
}

static void complete_builtin(void) {
    if (edit_cursor != edit_length) return;
    for (size_t i = 0; i < edit_length; ++i) if (edit[i] == ' ') return;
    size_t matches = 0; const char *match = 0;
    for (size_t i = 0; i < sizeof(builtin_names) / sizeof(builtin_names[0]); ++i)
        if (string_starts(builtin_names[i], edit)) { ++matches; match = builtin_names[i]; }
    if (matches == 1) {
        string_copy(edit, sizeof(edit), match); edit_length = string_length(edit);
        if (edit_length + 1 < sizeof(edit)) { edit[edit_length++] = ' '; edit[edit_length] = 0; }
        edit_cursor = edit_length;
    }
}

static void accept_line(void) {
    char submitted[COMMAND_BYTES];
    memcpy(submitted, edit, edit_length); submitted[edit_length] = 0;
    char prompt[LINE_BYTES]; size_t length = 0;
    append_text(prompt, sizeof(prompt), &length, "$ ");
    append_text(prompt, sizeof(prompt), &length, submitted); prompt[length] = 0;
    terminal_write(prompt, C_BLUE);
    if (edit_length) {
        if (history_count < HISTORY_COUNT) string_copy(history[history_count++], COMMAND_BYTES, submitted);
        else {
            for (size_t i = 1; i < HISTORY_COUNT; ++i) memcpy(history[i - 1], history[i], COMMAND_BYTES);
            string_copy(history[HISTORY_COUNT - 1], COMMAND_BYTES, submitted);
        }
        execute_line(submitted);
    }
    history_cursor = history_count;
    edit_length = edit_cursor = 0; edit[0] = 0;
}

static void scroll_terminal(int direction) {
    size_t page = grid_rows > 2 ? grid_rows - 2 : 1;
    size_t maximum = line_count > 1 ? line_count - 1 : 0;
    if (direction > 0) {
        scroll_offset = scroll_offset + page > maximum ? maximum : scroll_offset + page;
    } else {
        scroll_offset = scroll_offset > page ? scroll_offset - page : 0;
    }
}

static void handle_shell_csi(unsigned parameter) {
    if (parameter == 3) {
        if (edit_cursor < edit_length) {
            memmove(edit + edit_cursor, edit + edit_cursor + 1, edit_length - edit_cursor);
            --edit_length;
        }
    } else if (parameter == 5) scroll_terminal(1);
    else if (parameter == 6) scroll_terminal(-1);
    else if (parameter == 43) change_font_scale(1);
    else if (parameter == 45) change_font_scale(-1);
    else if (parameter == 101) cycle_tab(-1);
    else if (parameter == 102) cycle_tab(1);
}

static void handle_input(uint8_t byte) {
    if (escape_state) {
        if (escape_state == 1) { escape_state = byte == '[' ? 2 : 0; return; }
        if (escape_state == 2 && byte >= '0' && byte <= '9') {
            escape_parameter = (unsigned)(byte - '0');
            escape_state = 3;
            return;
        }
        if (escape_state == 3) {
            if (byte >= '0' && byte <= '9') {
                escape_parameter = escape_parameter * 10 + (unsigned)(byte - '0');
                return;
            }
            escape_state = 0;
            if (byte == '~') handle_shell_csi(escape_parameter);
            return;
        }
        escape_state = 0;
        if (byte == 'A' && history_cursor) history_load(--history_cursor);
        else if (byte == 'B') { if (history_cursor < history_count) ++history_cursor; history_load(history_cursor); }
        else if (byte == 'C' && edit_cursor < edit_length) ++edit_cursor;
        else if (byte == 'D' && edit_cursor) --edit_cursor;
        else if (byte == 'H') edit_cursor = 0;
        else if (byte == 'F') edit_cursor = edit_length;
        return;
    }
    if (byte == 0x1b) { escape_state = 1; return; }
    scroll_offset = 0;
    if (byte == '\n') { accept_line(); return; }
    if (byte == '\t') { complete_builtin(); return; }
    if (byte == 0x7f) {
        if (edit_cursor) {
            memmove(edit + edit_cursor - 1, edit + edit_cursor, edit_length - edit_cursor + 1);
            --edit_cursor; --edit_length;
        }
        return;
    }
    if (byte == 1) { edit_cursor = 0; return; }
    if (byte == 5) { edit_cursor = edit_length; return; }
    if (byte == 3) { terminal_write("^C", C_YELLOW); edit_length = edit_cursor = 0; edit[0] = 0; return; }
    if (byte == 11) { edit_length = edit_cursor; edit[edit_length] = 0; return; }
    if (byte == 12) { line_start = line_count = 0; return; }
    if (byte == 20) { create_tab(); return; } /* Ctrl-T: UTM reserves Ctrl-N */
    if (byte == 23) { reset_active_tab(); return; }
    if (byte == 21) {
        memmove(edit, edit + edit_cursor, edit_length - edit_cursor + 1);
        edit_length -= edit_cursor; edit_cursor = 0; return;
    }
    if (byte == 4) {
        if (!edit_length) process_exit(0);
        if (edit_cursor < edit_length) {
            memmove(edit + edit_cursor, edit + edit_cursor + 1, edit_length - edit_cursor);
            --edit_length;
        }
        return;
    }
    if (byte >= 32 && byte < 127 && edit_length + 1 < sizeof(edit)) {
        memmove(edit + edit_cursor + 1, edit + edit_cursor, edit_length - edit_cursor + 1);
        edit[edit_cursor++] = (char)byte; ++edit_length;
    }
}

static int surface_wait_completed(uint64_t capability, uint64_t sequence,
                                  SurfaceAcquireResponse *last) {
    for (size_t attempt = 0; attempt < 100000; ++attempt) {
        SurfaceAcquireResponse image = {0};
        if (system_call(SYSCALL_SURFACE_CONTROL, capability, SURFACE_ACQUIRE_OP,
                        SURFACE_ACQUIRE_RIGHT, &image, sizeof(image), boot.principal) >= 0) {
            SurfaceReleaseRequest release = {1, image.image_index, 0, 0, image.acquire_id};
            if (system_call(SYSCALL_SURFACE_CONTROL, capability, SURFACE_RELEASE_OP,
                            SURFACE_ACQUIRE_RIGHT, &release, sizeof(release),
                            boot.principal) < 0)
                return 0;
            *last = image;
            if (image.completed_sequence >= sequence) return 1;
        } else {
            __asm__ volatile("pause");
        }
    }
    return 0;
}

static int shell_self_test(void) {
    char storage[TOKEN_BYTES]; char *argv[MAX_ARGS];
    environment_set("SMOKE", "ready");
    size_t argc = tokenize("echo \"$SMOKE\" 'two words'", storage, argv);
    if (argc != 3 || !string_equal(argv[1], "ready") || !string_equal(argv[2], "two words"))
        return 1;
    execute_line("CHAIN=one && NEXT=two");
    if (!string_equal(environment_get("CHAIN"), "one") ||
        !string_equal(environment_get("NEXT"), "two")) return 2;
    int64_t calculated = 0;
    if (!calculate("(4096 * 4096) / 8 + 7", &calculated) || calculated != 2097159)
        return 27;
    char normalized[64];
    if (!normalize_path("/home/a/../system/demo", normalized, sizeof(normalized)) ||
        !string_equal(normalized, "/home/system/demo")) return 28;
    if (namespace_call("/home/system", FS_IS_DIRECTORY_OP, ROOT_LIST_RIGHT, 0, 0) != 1)
        return 29;
    int64_t listed = namespace_call("/system", FS_LIST_OP, ROOT_LIST_RIGHT,
                                    directory_bytes, sizeof(directory_bytes));
    if (listed <= 0 || (size_t)listed % sizeof(DirectoryRecord)) return 30;
    static const char persistence_signature[] = "emsh-objectfs-v1";
    uint64_t persistence = file_open("/home/system/.emsh-persistence",
                                     OPEN_READ | OPEN_WRITE | OPEN_CREATE);
    if (!persistence) return 31;
    char persisted[sizeof(persistence_signature)] = {0};
    int64_t persisted_bytes = file_transfer(persistence, FS_READ_OP, FILE_READ_RIGHT,
                                            0, persisted, sizeof(persisted) - 1);
    if (persisted_bytes == 0) {
        persisted_bytes = file_transfer(persistence, FS_WRITE_OP, FILE_WRITE_RIGHT, 0,
                                        (void *)persistence_signature,
                                        sizeof(persistence_signature) - 1);
    }
    capability_close(persistence);
    if (persisted_bytes != (int64_t)sizeof(persistence_signature) - 1) return 32;
    for (size_t index = 0; index < sizeof(persistence_signature) - 1; ++index)
        if (persisted[index] && persisted[index] != persistence_signature[index]) return 33;
    if (ark_request("status") != 0) return 3;
    SurfaceCreateRequest create = {0};
    create.version = 1;
    create.flags = SURFACE_FLAG_VISIBLE | SURFACE_FLAG_OPAQUE |
                   SURFACE_FLAG_FOCUSABLE | SURFACE_FLAG_REQUEST_FOCUS;
    create.width = 64;
    create.height = 64;
    create.image_count = 2;
    create.format = 1;
    if (system_call(SYSCALL_SURFACE_CONTROL, boot.gpu_capability, SURFACE_CREATE_OP,
                    SURFACE_CREATE_RIGHTS, &create, sizeof(create), boot.principal) < 0)
        return 4;
    SurfaceAcquireResponse acquired = {0};
    if (system_call(SYSCALL_SURFACE_CONTROL, create.surface_capability, SURFACE_ACQUIRE_OP,
                    SURFACE_ACQUIRE_RIGHT, &acquired, sizeof(acquired), boot.principal) < 0)
        return 5;
    if (!(acquired.state_flags & SURFACE_STATE_FOCUSED)) return 6;
    uint32_t *surface_pixels = (uint32_t *)(uintptr_t)acquired.address;
    for (size_t pixel = 0; pixel < 64u * 64u; ++pixel) surface_pixels[pixel] = 0x00101820u;
    SurfacePresentRequest present;
    present.version = 1;
    present.image_index = acquired.image_index;
    present.reserved = 0;
    present.x = 0;
    present.y = 0;
    present.width = 64;
    present.height = 64;
    present.acquire_id = acquired.acquire_id;
    present.sequence = 1;
    if (system_call(SYSCALL_SURFACE_CONTROL, create.surface_capability, SURFACE_PRESENT_OP,
                    SURFACE_PRESENT_RIGHT, &present, sizeof(present), boot.principal) < 0)
        return 7;
    SurfaceAcquireResponse first_state = {0};
    if (!surface_wait_completed(create.surface_capability, 1, &first_state)) return 8;
    if (!(first_state.state_flags & SURFACE_STATE_VISIBLE) || !first_state.visible_tiles) return 9;
    SurfaceReleaseRequest release = {1, acquired.image_index, 0, 0, acquired.acquire_id};
    if (system_call(SYSCALL_SURFACE_CONTROL, create.surface_capability, SURFACE_RELEASE_OP,
                    SURFACE_ACQUIRE_RIGHT, &release, sizeof(release), boot.principal) >= 0)
        return 10;

    SurfaceCreateRequest upper = {0};
    upper.version = 1;
    upper.flags = SURFACE_FLAG_VISIBLE | SURFACE_FLAG_OPAQUE |
                  SURFACE_FLAG_FOCUSABLE | SURFACE_FLAG_REQUEST_FOCUS;
    upper.width = 64;
    upper.height = 64;
    upper.image_count = 2;
    upper.format = 1;
    upper.z = 10;
    if (system_call(SYSCALL_SURFACE_CONTROL, boot.gpu_capability, SURFACE_CREATE_OP,
                    SURFACE_CREATE_RIGHTS, &upper, sizeof(upper), boot.principal) < 0)
        return 11;
    SurfaceAcquireResponse upper_image = {0};
    if (system_call(SYSCALL_SURFACE_CONTROL, upper.surface_capability, SURFACE_ACQUIRE_OP,
                    SURFACE_ACQUIRE_RIGHT, &upper_image, sizeof(upper_image), boot.principal) < 0)
        return 12;
    uint32_t *upper_pixels = (uint32_t *)(uintptr_t)upper_image.address;
    for (size_t pixel = 0; pixel < 64u * 64u; ++pixel) upper_pixels[pixel] = 0x00406080u;
    memset(&present, 0, sizeof(present));
    present.version = 1;
    present.image_index = upper_image.image_index;
    present.width = 64;
    present.height = 64;
    present.acquire_id = upper_image.acquire_id;
    present.sequence = 1;
    if (system_call(SYSCALL_SURFACE_CONTROL, upper.surface_capability, SURFACE_PRESENT_OP,
                    SURFACE_PRESENT_RIGHT, &present, sizeof(present),
                    boot.principal) < 0)
        return 13;
    SurfaceAcquireResponse upper_state = {0};
    if (!surface_wait_completed(upper.surface_capability, 1, &upper_state)) return 14;
    SurfaceAcquireResponse covered = {0};
    if (system_call(SYSCALL_SURFACE_CONTROL, create.surface_capability, SURFACE_ACQUIRE_OP,
                    SURFACE_ACQUIRE_RIGHT, &covered, sizeof(covered), boot.principal) < 0)
        return 15;
    if (!(covered.state_flags & SURFACE_STATE_FULLY_OCCLUDED) || covered.visible_tiles != 0)
        return 16;
    SurfaceReleaseRequest covered_release = {1, covered.image_index, 0, 0, covered.acquire_id};
    if (system_call(SYSCALL_SURFACE_CONTROL, create.surface_capability, SURFACE_RELEASE_OP,
                    SURFACE_ACQUIRE_RIGHT, &covered_release, sizeof(covered_release),
                    boot.principal) < 0)
        return 17;

    SurfaceConfigureRequest move;
    memset(&move, 0, sizeof(move));
    move.version = 1;
    move.flags = SURFACE_FLAG_VISIBLE | SURFACE_FLAG_REQUEST_FOCUS;
    move.x = -32;
    move.y = -32;
    move.z = 20;
    move.expected_focus_epoch = upper_state.focus_epoch;
    int64_t moved_epoch = system_call(SYSCALL_SURFACE_CONTROL, upper.surface_capability,
                                      SURFACE_CONFIGURE_OP, SURFACE_CONFIGURE_RIGHT,
                                      &move, sizeof(move), boot.principal);
    if (moved_epoch < 0) return 18;
    SurfaceAcquireResponse uncovered = {0};
    if (system_call(SYSCALL_SURFACE_CONTROL, create.surface_capability, SURFACE_ACQUIRE_OP,
                    SURFACE_ACQUIRE_RIGHT, &uncovered, sizeof(uncovered), boot.principal) < 0)
        return 19;
    if (uncovered.state_flags & SURFACE_STATE_FULLY_OCCLUDED) return 20;
    SurfaceReleaseRequest uncovered_release = {1, uncovered.image_index, 0, 0,
                                               uncovered.acquire_id};
    if (system_call(SYSCALL_SURFACE_CONTROL, create.surface_capability, SURFACE_RELEASE_OP,
                    SURFACE_ACQUIRE_RIGHT, &uncovered_release, sizeof(uncovered_release),
                    boot.principal) < 0)
        return 21;

    SurfaceConfigureRequest hide;
    memset(&hide, 0, sizeof(hide));
    hide.version = 1;
    hide.x = -32;
    hide.y = -32;
    hide.z = 20;
    hide.expected_focus_epoch = (uint64_t)moved_epoch;
    int64_t hidden_epoch = system_call(SYSCALL_SURFACE_CONTROL, upper.surface_capability,
                                       SURFACE_CONFIGURE_OP, SURFACE_CONFIGURE_RIGHT,
                                       &hide, sizeof(hide), boot.principal);
    if (hidden_epoch < 0) return 22;
    SurfaceAcquireResponse refocused = {0};
    if (system_call(SYSCALL_SURFACE_CONTROL, create.surface_capability, SURFACE_ACQUIRE_OP,
                    SURFACE_ACQUIRE_RIGHT, &refocused, sizeof(refocused), boot.principal) < 0)
        return 23;
    if (!(refocused.state_flags & SURFACE_STATE_FOCUSED)) return 24;
    SurfaceReleaseRequest refocused_release = {1, refocused.image_index, 0, 0,
                                               refocused.acquire_id};
    if (system_call(SYSCALL_SURFACE_CONTROL, create.surface_capability, SURFACE_RELEASE_OP,
                    SURFACE_ACQUIRE_RIGHT, &refocused_release, sizeof(refocused_release),
                    boot.principal) < 0)
        return 25;
    if (system_call(SYSCALL_SURFACE_CONTROL, upper.surface_capability, SURFACE_CONFIGURE_OP,
                    SURFACE_CONFIGURE_RIGHT, &move, sizeof(move), boot.principal) >= 0)
        return 26;
    capability_close(upper.surface_capability);
    capability_close(create.surface_capability);
    terminal_write("shell parser/editor authority self-test: PASS", C_GREEN);
    return 0;
}

static void shell_performance_report(void) {
    const size_t iterations = 1024;
    char storage[TOKEN_BYTES];
    char *argv[MAX_ARGS];
    int64_t calculated = 0;
    uint64_t tokenize_start = read_tsc();
    for (size_t index = 0; index < iterations; ++index)
        (void)tokenize("echo fast '$USER'", storage, argv);
    uint64_t tokenize_cycles = read_tsc() - tokenize_start;
    uint64_t calculate_start = read_tsc();
    for (size_t index = 0; index < iterations; ++index)
        (void)calculate("(4096 * 4096) / 8 + 7", &calculated);
    uint64_t calculate_cycles = read_tsc() - calculate_start;
    uint64_t dispatch_start = read_tsc();
    for (size_t index = 0; index < iterations; ++index)
        (void)execute_command("true");
    uint64_t dispatch_cycles = read_tsc() - dispatch_start;
    uint64_t per_us = fps_telemetry.cycles_per_us ? fps_telemetry.cycles_per_us : 1;
    char report[192]; size_t used = 0;
    append_text(report, sizeof(report), &used, "PERF_REPORT shell dispatch=");
    append_integer(report, sizeof(report), &used,
                   (int64_t)(dispatch_cycles * 1000 / iterations / per_us));
    append_text(report, sizeof(report), &used, "ns tokenize=");
    append_integer(report, sizeof(report), &used,
                   (int64_t)(tokenize_cycles * 1000 / iterations / per_us));
    append_text(report, sizeof(report), &used, "ns calculate=");
    append_integer(report, sizeof(report), &used,
                   (int64_t)(calculate_cycles * 1000 / iterations / per_us));
    append_text(report, sizeof(report), &used, "ns\n");
    report[used] = 0;
    console_log(report);
    terminal_write_n(report, used, C_GREEN);
}

static void shell_main(const ShellBootstrap *bootstrap) {
    if (!bootstrap || bootstrap->magic != 0x48534d4552554d45ull) process_exit(0xbad);
    memcpy(&boot, bootstrap, sizeof(boot));
    environment_set("HOME", "/");
    environment_set("USER", "system");
    environment_set("SHELL", "/system/emsh");
    environment_set("TERM", "emuru-256color");
    environment_set("PATH", "/system/bin");
    /* Do not inherit mutable smoke-process presentation state if executable
     * pages are ever deduplicated by a loader backend. Production sessions
     * always start from the intentional showcase shader. */
    background_shader = 3;
    star_animation_frame = 0;
    history_cursor = 0;
    tabs[0].initialized = 1;
    string_copy(tabs[0].working_directory, sizeof(tabs[0].working_directory), "/");
    string_copy(tabs[0].title, sizeof(tabs[0].title), "shell");
    /* Readiness is the first production frame. Decorative animation must never
     * sit between boot and an interactive prompt; users can select animated
     * shaders explicitly after the shell is accepting input. */
    if (!(boot.flags & 1)) background_shader = 2;
    console_log("Emuru emsh: persistent ring-3 shell entered\n");
    if (boot.flags & 1) {
        refresh_fps_telemetry();
        int result = shell_self_test();
        shell_performance_report();
        /* Exercise the text-heavy builtin without presenting an inert prompt.
         * The guard frame validates the real GPU submission path while
         * flowing directly into the production boot animation. */
        if (!result) (void)execute_command("help");
        render_boot_guard();
        process_exit((uint64_t)result);
    }
    refresh_fps_telemetry();
    /* Dense animated backgrounds are only a fast path when VirGL can execute
     * the fills. On 2D-only VirtIO (notably x86 emulation on Apple Silicon),
     * use the static sparse grid and render only terminal damage. The user can
     * still explicitly select another shader for visual demonstrations. */
    if (!(fps_telemetry.flags & GPU_TELEMETRY_ACCELERATED_3D))
        background_shader = 2;
    star_last_frame_tsc = read_tsc();
    render_shell();
    for (;;) {
        uint64_t input_operation = (fps_overlay ||
                                    ((background_shader == 1 || background_shader == 3 ||
                                      background_shader == 4) && !editor_active))
            ? INPUT_EVENT_OP : INPUT_OP;
        int64_t count = system_call(SYSCALL_INPUT_READ, boot.input_capability,
                                    input_operation, RIGHT_0,
                                    input_bytes, sizeof(input_bytes), boot.principal);
        if (count < 0) {
            terminal_write("input capability denied", C_RED);
            render_shell();
            process_exit((uint64_t)count);
        }
        for (int64_t i = 0; i < count; ++i) {
            if (editor_active) handle_editor_input(input_bytes[i]);
            else handle_input(input_bytes[i]);
        }
        if (count > 0 && fps_telemetry.cycles_per_us)
            star_resume_tsc = read_tsc() + fps_telemetry.cycles_per_us * 400000ull;
        int render_now = count > 0 || render_retry_pending;
        if ((background_shader == 1 || background_shader == 3 || background_shader == 4) &&
            !editor_active) {
            uint64_t now = read_tsc();
            uint64_t interval = fps_telemetry.cycles_per_us
                ? fps_telemetry.cycles_per_us *
                    (background_shader == 3 ? 33333ull : 83333ull) : 0;
            if (count == 0 && now >= star_resume_tsc &&
                (!interval || now - star_last_frame_tsc >= interval)) {
                star_last_frame_tsc = now;
                advance_star_animation();
                first_frame = 1;
                cell_buffer_valid = 0;
                render_now = 1;
            }
        }
        if (fps_overlay) {
            uint64_t now = read_tsc();
            uint64_t interval = fps_telemetry.cycles_per_us
                ? fps_telemetry.cycles_per_us * 250000ull : 0;
            if (!interval || now - fps_last_update_tsc >= interval) {
                refresh_fps_telemetry();
                render_now = 1;
            }
        }
        if (render_now) {
            if (editor_active) render_editor();
            else render_shell();
        }
    }
}

__attribute__((section(".text._start"), noreturn))
void _start(const ShellBootstrap *bootstrap) {
    shell_main(bootstrap);
    process_exit(0);
}
