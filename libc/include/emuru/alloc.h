#ifndef EMURU_ALLOC_H
#define EMURU_ALLOC_H
/* Write your own memory allocator.
 *
 * Fill in an `emuru_allocator`, check it, and install it: from then on malloc,
 * calloc, realloc and free in this process are yours. Blocks handed out before
 * that still go back to where they came from (`owns` tells them apart). Memory
 * comes from the kernel with emuru_memory_map.
 *
 *     int main(void) { return emuru_allocator_main(&mine); }
 *
 * checks and times an allocator against the ones below; `allocbench` is that
 * for the built-in ones. EMURU_ALLOCATOR=realtime|system in the environment
 * chooses one for any program without rebuilding it. */
#include <stddef.h>
#include <stdint.h>

typedef struct emuru_allocator {
    const char *name;
    void *self;
    /* `align` is a power of two, at least 16. 0 when out of memory. */
    void *(*allocate)(void *self, size_t size, size_t align);
    void (*release)(void *self, void *block);
    /* Bytes the caller may use in `block`, at least what was asked for. */
    size_t (*usable)(void *self, void *block);
    int (*owns)(void *self, const void *block);
} emuru_allocator;

/* 0 puts the built-in one back. Returns the allocator it replaces. */
const emuru_allocator *emuru_allocator_install(const emuru_allocator *a);

/* The default: best use of memory, no bound on a single call. */
const emuru_allocator *emuru_allocator_system(void);

/* Constant time in every case (two-level segregated fit), from a region mapped
 * and touched up front: no page fault, no system call, no search. For control
 * loops. 0 if the region cannot be mapped. */
const emuru_allocator *emuru_allocator_realtime(size_t region_bytes);

/* Bump allocation; everything is released at once by the reset. */
const emuru_allocator *emuru_allocator_arena(size_t region_bytes);
void emuru_arena_reset(const emuru_allocator *arena);

typedef struct {
    int ok;
    const char *fault;          /* what went wrong, when !ok */
    uint64_t operations;
    uint64_t allocate_p50, allocate_p99, allocate_max;   /* cycles */
    uint64_t release_p50, release_p99, release_max;
    uint64_t failed;            /* allocations it could not satisfy */
} emuru_allocator_report;

/* Drives an allocator with a fixed pseudo-random workload and verifies that
 * blocks are aligned, large enough, disjoint and keep their contents. */
void emuru_allocator_check(const emuru_allocator *a, emuru_allocator_report *out);
int emuru_allocator_main(const emuru_allocator *mine);
#endif
