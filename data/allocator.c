/* Your own malloc, on this machine:
 *
 *     tcc allocator.c -o allocator
 *     ./allocator
 *
 * A pool: blocks of a few fixed sizes, each size with its own free list. Both
 * operations are a pop or a push. Change it, break it, run it again; the
 * check says what went wrong and the table shows how it compares. */
#include <emuru/alloc.h>
#include <emuru/object.h>

#define REGION (64u << 20)
#define CLASSES 13          /* 32 bytes, 64, ... 128 KiB */

typedef struct node { struct node *next; } node;

static struct {
    unsigned char *base;
    size_t used;
    node *free[CLASSES];
} pool;

static int class_of(size_t size) {
    int c = 0;
    while (((size_t)32 << c) < size) ++c;
    return c;
}

/* 16 bytes in front of every block remember its class. */
static void *allocate(void *self, size_t size, size_t align) {
    int c = class_of(size + 16 + (align > 16 ? align : 0));
    if (c >= CLASSES) return 0;
    unsigned char *raw = (unsigned char *)pool.free[c];
    if (raw) pool.free[c] = pool.free[c]->next;
    else {
        size_t bytes = (size_t)32 << c;
        if (pool.used + bytes > REGION) return 0;
        raw = pool.base + pool.used;
        pool.used += bytes;
    }
    unsigned char *p = (unsigned char *)(((size_t)raw + 16 + align - 1) & ~(align - 1));
    ((unsigned *)p)[-1] = (unsigned)c;
    ((unsigned *)p)[-2] = (unsigned)(p - raw);
    return p;
}

static void release(void *self, void *block) {
    int c = (int)((unsigned *)block)[-1];
    node *n = (node *)((unsigned char *)block - ((unsigned *)block)[-2]);
    n->next = pool.free[c];
    pool.free[c] = n;
}

static size_t usable(void *self, void *block) {
    return ((size_t)32 << ((unsigned *)block)[-1]) - ((unsigned *)block)[-2];
}

static int owns(void *self, const void *block) {
    return (unsigned char *)block >= pool.base && (unsigned char *)block < pool.base + REGION;
}

int main(void) {
    static const emuru_allocator mine = { "mine", 0, allocate, release, usable, owns };
    pool.base = emuru_memory_map(REGION);
    if (!pool.base) return 1;
    return emuru_allocator_main(&mine);
}
