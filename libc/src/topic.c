/* Topics (see <emuru/topic.h>). */
#include <emuru/bootstrap.h>
#include <emuru/object.h>
#include <emuru/syscall.h>
#include <emuru/topic.h>
#include <string.h>

enum { OP_OPEN = 1, OP_PUBLISH = 2, OP_WAIT = 3, OP_WAKE = 4, OP_LIST = 5 };
enum { SUBSCRIBE_RIGHT = 1, PUBLISH_RIGHT = 2 };
enum { MODE_SUBSCRIBE = 1, MODE_PUBLISH = 2, MODE_CREATE = 4 };
#define DATA_OFFSET 4096u
#define HEAD_OFFSET 64u
#define WAITERS_OFFSET 72u

/* kernel/src/topic.rs OpenRequest */
typedef struct {
    uint32_t version, mode, kind, message_bytes, slots, axes;
    uint64_t lease_us, min_interval_us;
    int64_t min[EMURU_TOPIC_AXES], max[EMURU_TOPIC_AXES], rate[EMURU_TOPIC_AXES], initial[EMURU_TOPIC_AXES];
    char name[64];
    uint64_t token, address, bytes;
    uint32_t stride, shadow;
} open_request;

typedef struct {
    uint64_t sequence, stamp, publisher;
    uint32_t length, flags;
    unsigned char data[];
} slot;

static uint64_t principal(void) { return emuru_env()->principal; }
static uint64_t *head_of(const emuru_topic *t) { return (uint64_t *)(t->base + HEAD_OFFSET); }
static uint32_t *waiters_of(const emuru_topic *t) { return (uint32_t *)(t->base + WAITERS_OFFSET); }

/* Geometry comes from the kernel's reply, never from the shared header: a
 * publisher can write that, and must not be able to steer our reads. */
static slot *slot_of(const emuru_topic *t, uint64_t number) {
    return (slot *)(t->base + DATA_OFFSET + (number - 1) % t->slots * t->stride);
}

static int64_t micro(double v) {
    double scaled = v * 1e6;
    if (scaled != scaled) return 0;
    if (scaled > 9.2e18) return INT64_MAX;
    if (scaled < -9.2e18) return -INT64_MAX;
    return (int64_t)(scaled < 0 ? scaled - 0.5 : scaled + 0.5);
}

static long open_topic(open_request *r, const char *name, emuru_topic *out) {
    uint64_t space = emuru_env()->topics;
    if (!space) return EMURU_EPERM;
    size_t length = strlen(name);
    if (length >= sizeof(r->name)) return EMURU_EINVAL;
    memcpy(r->name, name, length + 1);
    r->version = 1;
    long result = emuru_syscall(SYS_TOPIC, space, OP_OPEN, 0, r, sizeof(*r), principal());
    if (result < 0) return result;
    memset(out, 0, sizeof(*out));
    out->token = r->token;
    out->base = (unsigned char *)r->address;
    out->bytes = r->bytes;
    out->kind = r->kind;
    out->message_bytes = r->message_bytes;
    out->slots = r->slots;
    out->stride = r->stride;
    out->axes = r->axes;
    out->shadow = r->shadow;
    return 0;
}

long emuru_topic_advertise(const char *name, size_t message_bytes, unsigned slots, emuru_topic *out) {
    open_request r = { .mode = MODE_PUBLISH | MODE_CREATE, .kind = EMURU_TOPIC_STREAM,
                       .message_bytes = (uint32_t)message_bytes, .slots = slots };
    if (message_bytes > UINT32_MAX) return EMURU_EINVAL;
    long result = open_topic(&r, name, out);
    if (!result) out->count = __atomic_load_n(head_of(out), __ATOMIC_ACQUIRE);
    return result;
}

void *emuru_topic_loan(emuru_topic *t) {
    slot *s = slot_of(t, t->count + 1);
    __atomic_store_n(&s->sequence, 0, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    return s->data;
}

void emuru_topic_publish(emuru_topic *t) {
    uint64_t number = ++t->count;
    slot *s = slot_of(t, number);
    s->stamp = __builtin_ia32_rdtsc();
    s->publisher = emuru_env()->pid;
    s->length = t->message_bytes;
    s->flags = 0;
    __atomic_store_n(&s->sequence, number, __ATOMIC_RELEASE);
    /* Sequentially consistent against the kernel's raise-then-check: either
     * we see the sleeper, or it sees this record. */
    __atomic_store_n(head_of(t), number, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(waiters_of(t), __ATOMIC_SEQ_CST))
        emuru_syscall(SYS_TOPIC, t->token, OP_WAKE, 0, 0, 0, principal());
}

long emuru_topic_subscribe(const char *name, emuru_topic *out) {
    open_request r = { .mode = MODE_SUBSCRIBE };
    return open_topic(&r, name, out);
}

static int read_record(emuru_topic *t, uint64_t number, emuru_record *out) {
    slot *s = slot_of(t, number);
    if (__atomic_load_n(&s->sequence, __ATOMIC_ACQUIRE) != number) return 0;
    out->data = s->data;
    out->sequence = number;
    out->stamp = s->stamp;
    out->publisher = s->publisher;
    out->length = t->message_bytes;
    out->flags = s->flags;
    return emuru_record_valid(t, out);
}

int emuru_topic_next(emuru_topic *t, emuru_record *out) {
    for (;;) {
        uint64_t head = __atomic_load_n(head_of(t), __ATOMIC_ACQUIRE);
        if (t->count >= head) return 0;
        /* One slot of margin: the oldest may be being overwritten now. */
        if (head - t->count >= t->slots) t->count = head - t->slots + 1;
        if (read_record(t, ++t->count, out)) return 1;
    }
}

int emuru_topic_latest(emuru_topic *t, emuru_record *out) {
    for (;;) {
        uint64_t head = __atomic_load_n(head_of(t), __ATOMIC_ACQUIRE);
        if (head <= t->count) return 0;
        if (read_record(t, head, out)) { t->count = head; return 1; }
        t->count = head - 1;
    }
}

int emuru_record_valid(const emuru_topic *t, const emuru_record *record) {
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return __atomic_load_n(&slot_of(t, record->sequence)->sequence, __ATOMIC_RELAXED) == record->sequence;
}

long emuru_topic_wait(emuru_topic *t, uint64_t timeout_us) {
    if (__atomic_load_n(head_of(t), __ATOMIC_ACQUIRE) > t->count) return 1;
    long result = emuru_syscall(SYS_TOPIC, t->token, OP_WAIT, t->count, 0, timeout_us, principal());
    if (result < 0) return result;
    return __atomic_load_n(head_of(t), __ATOMIC_ACQUIRE) > t->count;
}

void emuru_topic_close(emuru_topic *t) {
    if (t->token) emuru_object_close(t->token);
    memset(t, 0, sizeof(*t));
}

long emuru_actuator_declare(const char *name, unsigned axes, const emuru_actuator_limits *limits, emuru_topic *out) {
    if (!axes || axes > EMURU_TOPIC_AXES) return EMURU_EINVAL;
    open_request r = { .mode = MODE_SUBSCRIBE | MODE_CREATE, .kind = EMURU_TOPIC_COMMAND, .slots = 64, .axes = axes,
                       .lease_us = limits->lease_ms * 1000ull,
                       .min_interval_us = limits->hz ? 1000000u / limits->hz : 0 };
    for (unsigned i = 0; i < axes; ++i) {
        r.min[i] = micro(limits->min[i]);
        r.max[i] = micro(limits->max[i]);
        r.rate[i] = micro(limits->rate[i]);
        r.initial[i] = micro(limits->initial[i]);
    }
    long result = open_topic(&r, name, out);
    /* A device that comes back does not replay commands it missed. */
    if (!result) out->count = __atomic_load_n(head_of(out), __ATOMIC_ACQUIRE);
    return result;
}

long emuru_topic_command_open(const char *name, emuru_topic *out) {
    open_request r = { .mode = MODE_PUBLISH };
    long result = open_topic(&r, name, out);
    if (!result && out->kind != EMURU_TOPIC_COMMAND) {
        emuru_topic_close(out);
        return EMURU_EINVAL;
    }
    return result;
}

long emuru_topic_command(emuru_topic *t, const double *values, unsigned axes) {
    int64_t wanted[EMURU_TOPIC_AXES];
    if (axes != t->axes) return EMURU_EINVAL;
    for (unsigned i = 0; i < axes; ++i) wanted[i] = micro(values[i]);
    return emuru_syscall(SYS_TOPIC, t->token, OP_PUBLISH, 0, wanted, axes * sizeof(*wanted), principal());
}

void emuru_topic_release(emuru_topic *t) {
    emuru_syscall(SYS_TOPIC, t->token, OP_PUBLISH, 0, 0, 0, principal());
}

double emuru_command_value(const emuru_record *record, unsigned axis) {
    return (double)((const int64_t *)record->data)[axis] / 1e6;
}

long emuru_topic_list(char *out, size_t capacity) {
    if (!emuru_env()->topics) return EMURU_EPERM;
    if (!capacity) return EMURU_EINVAL;
    long n = emuru_syscall(SYS_TOPIC, emuru_env()->topics, OP_LIST, 0, out, capacity - 1, principal());
    out[n > 0 ? n : 0] = 0;
    return n;
}
