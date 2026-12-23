/* Programmable allocators (see <emuru/alloc.h>). */
#include <emuru/alloc.h>
#include <emuru/object.h>
#include <emuru/syscall.h>
#include <stdio.h>
#include <string.h>

typedef struct { unsigned char *base; size_t bytes; } region;

static int region_map(region *r, size_t bytes) {
    r->bytes = (bytes + 4095) & ~(size_t)4095;
    r->base = emuru_memory_map(r->bytes);
    if (!r->base) return 0;
    for (size_t i = 0; i < r->bytes; i += 4096) ((volatile unsigned char *)r->base)[i] = 0;
    return 1;
}
static int region_owns(const region *r, const void *p) {
    return (const unsigned char *)p >= r->base && (const unsigned char *)p < r->base + r->bytes;
}

/* ---- arena ---------------------------------------------------------------- */

typedef struct { region r; size_t used; emuru_allocator a; } arena;

static void *arena_allocate(void *self, size_t size, size_t align) {
    arena *m = self;
    uintptr_t at = ((uintptr_t)m->r.base + m->used + sizeof(size_t) + align - 1) & ~(uintptr_t)(align - 1);
    size_t offset = at - (uintptr_t)m->r.base;
    if (offset > m->r.bytes || size > m->r.bytes - offset) return 0;
    ((size_t *)at)[-1] = size;
    m->used = offset + size;
    return (void *)at;
}
static void arena_release(void *self, void *block) { (void)self; (void)block; }
static size_t arena_usable(void *self, void *block) { (void)self; return ((size_t *)block)[-1]; }
static int arena_owns(void *self, const void *block) { return region_owns(&((arena *)self)->r, block); }

const emuru_allocator *emuru_allocator_arena(size_t bytes) {
    region r;
    if (!region_map(&r, bytes + sizeof(arena))) return 0;
    arena *m = (arena *)r.base;
    m->r.base = r.base + ((sizeof(arena) + 15) & ~(size_t)15);
    m->r.bytes = r.bytes - (size_t)(m->r.base - r.base);
    m->a = (emuru_allocator){ "arena", m, arena_allocate, arena_release, arena_usable, arena_owns };
    return &m->a;
}
void emuru_arena_reset(const emuru_allocator *a) { ((arena *)a->self)->used = 0; }

/* ---- realtime: two-level segregated fit (Masmano et al., 2004) ------------ */

/* Free blocks sit in lists by size class: a power of two split into 16. Two
 * bitmaps find the first class that is large enough with two bit scans, and
 * a freed block merges with its neighbours, so no path contains a loop. */
#define STEP_LOG 4
#define STEPS (1 << STEP_LOG)
#define LEVELS 32
#define SMALL 256u
#define FREE 1u
#define PREVIOUS_FREE 2u
#define MASK (~(size_t)3)
#define OVERHEAD 16u

typedef struct block {
    struct block *previous;     /* neighbour below, valid if it is free */
    size_t size;                /* payload bytes | flags */
    struct block *next_free, *previous_free;
} block;

typedef struct {
    region r;
    uint32_t levels;
    uint32_t steps[LEVELS];
    block *lists[LEVELS][STEPS];
    emuru_allocator a;
} realtime;

static size_t block_bytes(const block *b) { return b->size & MASK; }
static block *after(block *b) { return (block *)((char *)b + OVERHEAD + block_bytes(b)); }

static void classify(size_t size, int *level, int *step) {
    if (size < SMALL) {
        *level = 0;
        *step = (int)(size / (SMALL / STEPS));
        return;
    }
    int log = 63 - __builtin_clzl(size);
    *level = log - 7;
    *step = (int)(size >> (log - STEP_LOG)) & (STEPS - 1);
}

static void list_add(realtime *m, block *b) {
    int l, s;
    classify(block_bytes(b), &l, &s);
    b->previous_free = 0;
    b->next_free = m->lists[l][s];
    if (b->next_free) b->next_free->previous_free = b;
    m->lists[l][s] = b;
    m->levels |= 1u << l;
    m->steps[l] |= 1u << s;
    b->size |= FREE;
    block *n = after(b);
    n->previous = b;
    n->size |= PREVIOUS_FREE;
}

static void list_remove(realtime *m, block *b) {
    int l, s;
    classify(block_bytes(b), &l, &s);
    if (b->next_free) b->next_free->previous_free = b->previous_free;
    if (b->previous_free) b->previous_free->next_free = b->next_free;
    else if (!(m->lists[l][s] = b->next_free) && !(m->steps[l] &= ~(1u << s))) m->levels &= ~(1u << l);
    b->size &= ~(size_t)FREE;
    after(b)->size &= ~(size_t)PREVIOUS_FREE;
}

/* A free block of at least `size`. Rounding the request up to its class means
 * every block in the class found is large enough: the head will do. */
static block *find(realtime *m, size_t size) {
    int l, s;
    if (size >= SMALL) size += ((size_t)1 << (63 - __builtin_clzl(size) - STEP_LOG)) - 1;
    else size += SMALL / STEPS - 1;
    classify(size, &l, &s);
    if (l >= LEVELS) return 0;
    uint32_t steps = m->steps[l] & (~0u << s);
    if (!steps) {
        uint32_t levels = l + 1 < 32 ? m->levels & (~0u << (l + 1)) : 0;
        if (!levels) return 0;
        l = __builtin_ctz(levels);
        steps = m->steps[l];
    }
    return m->lists[l][__builtin_ctz(steps)];
}

/* Gives the tail of an in-use block back if it can stand on its own. */
static void trim(realtime *m, block *b, size_t size) {
    size_t spare = block_bytes(b) - size;
    if (spare < OVERHEAD + 32) return;
    b->size = size | (b->size & ~MASK);
    block *rest = after(b);
    rest->size = spare - OVERHEAD;
    list_add(m, rest);
}

static void *realtime_allocate(void *self, size_t size, size_t align) {
    realtime *m = self;
    if (size > m->r.bytes) return 0;
    size = size < 16 ? 16 : (size + 15) & ~(size_t)15;
    size_t slack = align > 16 ? align + OVERHEAD + 32 : 0;
    block *b = find(m, size + slack);
    if (!b) return 0;
    list_remove(m, b);
    if (slack) {
        uintptr_t start = (uintptr_t)b + OVERHEAD;
        if (start & (align - 1)) {
            /* Leave a free block below so that the payload lands aligned. */
            uintptr_t at = (start + OVERHEAD + 32 + align - 1) & ~(uintptr_t)(align - 1);
            size_t lead = at - start - OVERHEAD, whole = block_bytes(b);
            b->size = lead | (b->size & ~MASK);
            block *aligned = after(b);
            aligned->size = whole - lead - OVERHEAD;
            list_add(m, b);
            b = aligned;
        }
    }
    trim(m, b, size);
    return (char *)b + OVERHEAD;
}

static void realtime_release(void *self, void *p) {
    realtime *m = self;
    block *b = (block *)((char *)p - OVERHEAD);
    block *n = after(b);
    if (n->size & FREE) {
        list_remove(m, n);
        b->size += OVERHEAD + block_bytes(n);
    }
    if (b->size & PREVIOUS_FREE) {
        block *below = b->previous;
        list_remove(m, below);
        below->size += OVERHEAD + block_bytes(b);
        b = below;
    }
    list_add(m, b);
}

static size_t realtime_usable(void *self, void *p) {
    (void)self;
    return block_bytes((block *)((char *)p - OVERHEAD));
}
static int realtime_owns(void *self, const void *p) { return region_owns(&((realtime *)self)->r, p); }

const emuru_allocator *emuru_allocator_realtime(size_t bytes) {
    region r;
    if (bytes > (size_t)1 << 36 || !region_map(&r, bytes + sizeof(realtime) + 4096)) return 0;
    realtime *m = (realtime *)r.base;
    m->r = r;
    m->a = (emuru_allocator){ "realtime", m, realtime_allocate, realtime_release, realtime_usable, realtime_owns };
    size_t start = (sizeof(realtime) + 15) & ~(size_t)15;
    block *first = (block *)(r.base + start);
    first->size = r.bytes - start - 2 * OVERHEAD;
    after(first)->size = 0;     /* the end: in use, never merged */
    list_add(m, first);
    return &m->a;
}

/* ---- check ------------------------------------------------------------------ */

#define LIVE 512
#define ROUNDS 20000

typedef struct { unsigned char *p; size_t size; unsigned char mark; } held;

static uint64_t cycles(void) { return __builtin_ia32_rdtsc(); }

static void sort(uint32_t *v, int n) {
    for (int gap = n / 2; gap; gap /= 2)
        for (int i = gap; i < n; ++i) {
            uint32_t x = v[i];
            int j = i;
            for (; j >= gap && v[j - gap] > x; j -= gap) v[j] = v[j - gap];
            v[j] = x;
        }
}

static int intact(const held *h) {
    size_t step = h->size > 256 ? h->size / 64 : 1;
    for (size_t i = 0; i < h->size; i += step) if (h->p[i] != h->mark) return 0;
    return h->p[h->size - 1] == h->mark;
}

void emuru_allocator_check(const emuru_allocator *a, emuru_allocator_report *out) {
    static held live[LIVE];
    static uint32_t in[ROUNDS], back[ROUNDS];
    memset(live, 0, sizeof(live));
    memset(out, 0, sizeof(*out));
    uint64_t seed = 0x9e3779b97f4a7c15ull;
    int taken = 0, given = 0;
    for (int round = 0; round < ROUNDS && !out->fault; ++round) {
        seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
        held *h = &live[seed % LIVE];
        if (h->p) {
            if (!intact(h)) { out->fault = "a block's contents changed while it was held"; break; }
            uint64_t t = cycles();
            a->release(a->self, h->p);
            back[given++] = (uint32_t)(cycles() - t);
            h->p = 0;
            continue;
        }
        /* Mostly small, some large, as real programs are. */
        unsigned kind = (unsigned)(seed >> 20) % 16;
        size_t size = 1 + (size_t)(seed >> 32) % (kind < 11 ? 256 : kind < 15 ? 4096 : 65536);
        size_t align = (size_t)16 << ((seed >> 26) % 8 == 0 ? (seed >> 29) % 5 : 0);
        uint64_t t = cycles();
        unsigned char *p = a->allocate(a->self, size, align);
        uint64_t spent = cycles() - t;
        if (!p) { ++out->failed; continue; }
        in[taken++] = (uint32_t)spent;
        if ((uintptr_t)p & (align - 1)) out->fault = "a block is not aligned as asked";
        else if (!a->owns(a->self, p)) out->fault = "owns() denies a block it just returned";
        else if (a->usable(a->self, p) < size) out->fault = "usable() is less than what was asked for";
        for (int i = 0; i < LIVE && !out->fault; ++i)
            if (live[i].p && p < live[i].p + live[i].size && live[i].p < p + size) out->fault = "two live blocks overlap";
        if (out->fault) break;
        *h = (held){ p, size, (unsigned char)(seed >> 8) };
        memset(p, h->mark, size);
    }
    for (int i = 0; i < LIVE; ++i) {
        if (!live[i].p) continue;
        if (!out->fault && !intact(&live[i])) out->fault = "a block's contents changed while it was held";
        if (!out->fault) a->release(a->self, live[i].p);
    }
    if (!taken && !out->fault) out->fault = "it never returned a block";
    out->operations = (uint64_t)taken + (uint64_t)given;
    out->ok = !out->fault;
    if (taken) {
        sort(in, taken);
        out->allocate_p50 = in[taken / 2]; out->allocate_p99 = in[taken * 99 / 100]; out->allocate_max = in[taken - 1];
    }
    if (given) {
        sort(back, given);
        out->release_p50 = back[given / 2]; out->release_p99 = back[given * 99 / 100]; out->release_max = back[given - 1];
    }
}

int emuru_allocator_main(const emuru_allocator *mine) {
    const emuru_allocator *all[4] = { mine, emuru_allocator_system(), emuru_allocator_realtime(16u << 20),
                                      emuru_allocator_arena(64u << 20) };
    uint64_t mhz = (uint64_t)emuru_call(SYS_TIME, TIME_CYCLES_PER_US, 0, 0, 0);
    if (!mhz) mhz = 1;
    int status = 0;
    printf("%-10s %28s   %28s\n", "", "allocate ns", "release ns");
    printf("%-10s %8s %8s %10s   %8s %8s %10s\n", "", "p50", "p99", "worst", "p50", "p99", "worst");
    for (int i = mine ? 0 : 1; i < 4; ++i) {
        if (!all[i]) continue;
        emuru_allocator_report r;
        emuru_allocator_check(all[i], &r);
        if (!r.ok) {
            printf("%-10s FAILED: %s\n", all[i]->name, r.fault);
            if (all[i] == mine) status = 1;
            continue;
        }
#define NS(x) ((unsigned long)((x) * 1000 / mhz))
        printf("%-10s %8lu %8lu %10lu   %8lu %8lu %10lu", all[i]->name, NS(r.allocate_p50), NS(r.allocate_p99),
               NS(r.allocate_max), NS(r.release_p50), NS(r.release_p99), NS(r.release_max));
        if (r.failed) printf("   %lu refused", (unsigned long)r.failed);
        printf("\n");
    }
    return status;
}
