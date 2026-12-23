/* General-purpose allocator: boundary tags + segregated free lists over 4 MiB
 * arenas from the kernel, with direct mappings for large blocks. Freed chunks
 * coalesce with both neighbours, so long-running GUI apps do not fragment. */
#include <emuru/alloc.h>
#include <emuru/object.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#define ALIGN 16u
#define HEADER 16u
#define MIN_CHUNK 32u
#define ARENA_BYTES (4u << 20)
#define DIRECT_THRESHOLD (512u << 10)
#define IN_USE 1u
#define PREV_IN_USE 2u
#define DIRECT 4u
#define FLAGS 7u
#define SMALL_BINS 64
#define BIN_COUNT (SMALL_BINS + 40)

typedef struct chunk {
    size_t prev_size; /* valid only when the previous chunk is free */
    size_t size;      /* chunk size | flags */
    struct chunk *next, *prev; /* free chunks only */
} chunk;

static chunk *bins[BIN_COUNT];

static inline size_t csize(const chunk *c) { return c->size & ~(size_t)FLAGS; }
static inline chunk *next_chunk(chunk *c) { return (chunk *)((char *)c + csize(c)); }
static inline void *payload(chunk *c) { return (char *)c + HEADER; }
static inline chunk *from_payload(void *p) { return (chunk *)((char *)p - HEADER); }

static int bin_index(size_t size) {
    if (size < SMALL_BINS * ALIGN) return (int)(size / ALIGN);
    int log = 63 - __builtin_clzl(size);
    int sub = (int)((size >> (log - 2)) & 3);
    int index = SMALL_BINS + (log - 10) * 4 + sub;
    return index >= BIN_COUNT ? BIN_COUNT - 1 : index;
}

static void unlink_chunk(chunk *c) {
    int index = bin_index(csize(c));
    if (c->prev) c->prev->next = c->next; else bins[index] = c->next;
    if (c->next) c->next->prev = c->prev;
}

static void insert_chunk(chunk *c) {
    int index = bin_index(csize(c));
    c->prev = 0;
    c->next = bins[index];
    if (c->next) c->next->prev = c;
    bins[index] = c;
}

/* Marks a free chunk: set footer (next->prev_size) and clear next's PREV_IN_USE. */
static void set_free(chunk *c, size_t size) {
    c->size = size | (c->size & PREV_IN_USE);
    chunk *n = next_chunk(c);
    n->prev_size = size;
    n->size &= ~(size_t)PREV_IN_USE;
}

static int grow(size_t need) {
    size_t bytes = ARENA_BYTES;
    if (need + 64 > bytes) bytes = (need + 64 + 0xfffff) & ~(size_t)0xfffff;
    char *base = emuru_memory_map(bytes);
    if (!base) return 0;
    /* [chunk ... free ...][fence header] */
    chunk *c = (chunk *)base;
    size_t size = bytes - HEADER;
    c->prev_size = 0;
    c->size = size | PREV_IN_USE;
    chunk *fence = (chunk *)(base + size);
    fence->prev_size = size;
    fence->size = 0 | IN_USE; /* zero-sized, permanently in use */
    insert_chunk(c);
    return 1;
}

static size_t request_size(size_t size) {
    if (size > ((size_t)1 << 46)) return 0;
    size_t total = (size + HEADER + ALIGN - 1) & ~(size_t)(ALIGN - 1);
    return total < MIN_CHUNK ? MIN_CHUNK : total;
}

static void *direct_alloc(size_t size) {
    size_t bytes = (size + HEADER + 4095) & ~(size_t)4095;
    chunk *c = emuru_memory_map(bytes);
    if (!c) return 0;
    c->prev_size = 0;
    c->size = bytes | IN_USE | DIRECT;
    return payload(c);
}

static void *system_malloc(size_t size) {
    if (!size) size = 1;
    size_t need = request_size(size);
    if (!need) { errno = ENOMEM; return 0; }
    if (need >= DIRECT_THRESHOLD) {
        void *p = direct_alloc(size);
        if (!p) errno = ENOMEM;
        return p;
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
        for (int index = bin_index(need); index < BIN_COUNT; ++index) {
            for (chunk *c = bins[index]; c; c = c->next) {
                size_t have = csize(c);
                if (have < need) continue;
                unlink_chunk(c);
                if (have - need >= MIN_CHUNK) {
                    chunk *rest = (chunk *)((char *)c + need);
                    rest->size = PREV_IN_USE;
                    set_free(rest, have - need);
                    insert_chunk(rest);
                    have = need;
                }
                c->size = have | IN_USE | (c->size & PREV_IN_USE);
                next_chunk(c)->size |= PREV_IN_USE;
                return payload(c);
            }
        }
        if (!grow(need)) break;
    }
    errno = ENOMEM;
    return 0;
}

static void system_free(void *pointer) {
    chunk *c = from_payload(pointer);
    if (c->size & DIRECT) { emuru_memory_unmap(c); return; }
    size_t size = csize(c);
    if (!(c->size & PREV_IN_USE)) {
        chunk *previous = (chunk *)((char *)c - c->prev_size);
        unlink_chunk(previous);
        size += csize(previous);
        c = previous;
    }
    chunk *n = (chunk *)((char *)c + size);
    if (!(n->size & IN_USE)) {
        unlink_chunk(n);
        size += csize(n);
    }
    c->size = (c->size & PREV_IN_USE);
    set_free(c, size);
    insert_chunk(c);
}

/* ---- the process's allocator ---------------------------------------------- */

static const emuru_allocator *installed;
static int chosen;

/* EMURU_ALLOCATOR picks one for a program that knows nothing about it. */
static void choose(void) {
    chosen = 1;
    const char *name = getenv("EMURU_ALLOCATOR");
    if (name && !strcmp(name, "realtime")) installed = emuru_allocator_realtime(64u << 20);
}

const emuru_allocator *emuru_allocator_install(const emuru_allocator *a) {
    const emuru_allocator *before = installed ? installed : emuru_allocator_system();
    chosen = 1;
    installed = a == emuru_allocator_system() ? 0 : a;
    return before;
}

static inline int foreign(const void *p) { return installed && installed->owns(installed->self, p); }

void *malloc(size_t size) {
    if (__builtin_expect(!chosen, 0)) choose();
    if (__builtin_expect(installed != 0, 0)) {
        void *p = installed->allocate(installed->self, size ? size : 1, ALIGN);
        if (!p) errno = ENOMEM;
        return p;
    }
    return system_malloc(size);
}

void free(void *pointer) {
    if (!pointer) return;
    if (__builtin_expect(installed != 0, 0) && foreign(pointer)) installed->release(installed->self, pointer);
    else system_free(pointer);
}

size_t emuru_allocation_size(void *pointer) {
    if (!pointer) return 0;
    if (foreign(pointer)) return installed->usable(installed->self, pointer);
    return csize(from_payload(pointer)) - HEADER;
}

void *calloc(size_t count, size_t size) {
    if (size && count > (size_t)-1 / size) { errno = ENOMEM; return 0; }
    void *p = malloc(count * size);
    if (p) memset(p, 0, count * size);
    return p;
}

void *realloc(void *pointer, size_t size) {
    if (!pointer) return malloc(size);
    if (!size) { free(pointer); return 0; }
    size_t old = emuru_allocation_size(pointer);
    if (size <= old) return pointer;
    chunk *c = from_payload(pointer);
    if (!foreign(pointer) && !(c->size & DIRECT)) {
        /* Grow in place when the next chunk is free and large enough. */
        size_t need = request_size(size);
        chunk *n = next_chunk(c);
        if (!(n->size & IN_USE) && csize(c) + csize(n) >= need) {
            unlink_chunk(n);
            size_t total = csize(c) + csize(n);
            if (total - need >= MIN_CHUNK) {
                chunk *rest = (chunk *)((char *)c + need);
                rest->size = PREV_IN_USE;
                set_free(rest, total - need);
                insert_chunk(rest);
                total = need;
            }
            c->size = total | IN_USE | (c->size & PREV_IN_USE);
            next_chunk(c)->size |= PREV_IN_USE;
            return pointer;
        }
    }
    void *fresh = malloc(size);
    if (!fresh) return 0;
    memcpy(fresh, pointer, old);
    free(pointer);
    return fresh;
}

static int aligned_allocation(void **out, size_t alignment, size_t size) {
    if (alignment < ALIGN || (alignment & (alignment - 1))) return EINVAL;
    if (alignment == ALIGN) { *out = system_malloc(size); return *out ? 0 : ENOMEM; }
    /* Over-allocate, then give the misaligned prefix back as its own chunk. */
    char *raw = system_malloc(size + alignment + MIN_CHUNK);
    if (!raw) return ENOMEM;
    chunk *c = from_payload(raw);
    if (c->size & DIRECT || ((uintptr_t)raw & (alignment - 1)) == 0) { *out = raw; return 0; }
    uintptr_t aligned = ((uintptr_t)raw + MIN_CHUNK + alignment - 1) & ~(uintptr_t)(alignment - 1);
    chunk *aligned_chunk = from_payload((void *)aligned);
    size_t lead = (char *)aligned_chunk - (char *)c;
    size_t total = csize(c);
    aligned_chunk->size = (total - lead) | IN_USE | PREV_IN_USE;
    c->size = lead | IN_USE | (c->size & PREV_IN_USE);
    system_free(payload(c));
    *out = (void *)aligned;
    return 0;
}

void *aligned_alloc(size_t alignment, size_t size) {
    if (!chosen) choose();
    if (installed) {
        void *p = alignment & (alignment - 1) ? 0 : installed->allocate(installed->self, size ? size : 1, alignment < ALIGN ? ALIGN : alignment);
        if (!p) errno = ENOMEM;
        return p;
    }
    void *p = 0;
    return aligned_allocation(&p, alignment < ALIGN ? ALIGN : alignment, size) ? 0 : p;
}

static void *system_allocate(void *self, size_t size, size_t align) {
    void *p = 0;
    (void)self;
    return aligned_allocation(&p, align < ALIGN ? ALIGN : align, size) ? 0 : p;
}
static void system_release(void *self, void *block) { (void)self; system_free(block); }
static size_t system_usable(void *self, void *block) { (void)self; return csize(from_payload(block)) - HEADER; }
static int system_owns(void *self, const void *block) { (void)self; return !foreign(block); }

const emuru_allocator *emuru_allocator_system(void) {
    static const emuru_allocator system = { "system", 0, system_allocate, system_release, system_usable, system_owns };
    return &system;
}
