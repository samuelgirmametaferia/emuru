#ifndef EMURU_TOPIC_H
#define EMURU_TOPIC_H
/* Topics: shared rings between the programs of a robot.
 *
 * A stream (camera, joint state) has one publisher, which writes records in
 * place; subscribers read the same bytes. Access is decided when the topic is
 * opened and held by the page tables afterwards, so a message costs no system
 * call unless somebody is asleep waiting for it.
 *
 * A command topic drives an actuator. Commands go through the kernel, which
 * holds them inside the device's limits and the sender's grant, and publishes
 * a HOLD record itself when the sender stops, exits or loses its grant.
 * Command values are signed millionths of a unit. */
#include <stddef.h>
#include <stdint.h>

#define EMURU_TOPIC_AXES 8

enum { EMURU_TOPIC_STREAM = 1, EMURU_TOPIC_COMMAND = 2 };
enum { EMURU_RECORD_HOLD = 1, EMURU_RECORD_CLAMPED = 2 };
enum { EMURU_EBUSY = -16, EMURU_EEXIST = -17 };

typedef struct {
    uint64_t token;
    unsigned char *base;
    uint64_t bytes;
    uint32_t kind, message_bytes, slots, stride, axes;
    /* The grant sends commands to NAME.shadow instead of the actuator. */
    uint32_t shadow;
    /* Records this side has consumed (subscriber) or written (publisher). */
    uint64_t count;
} emuru_topic;

typedef struct {
    const void *data;
    uint64_t sequence;
    uint64_t stamp;      /* TSC when it was published */
    uint64_t publisher;  /* pid or agent; 0 is the kernel */
    uint32_t length, flags;
} emuru_record;

typedef struct {
    double min[EMURU_TOPIC_AXES], max[EMURU_TOPIC_AXES];
    double rate[EMURU_TOPIC_AXES];     /* largest change per second */
    double initial[EMURU_TOPIC_AXES];  /* where the actuator is now */
    unsigned hz;                       /* most commands per second, 0 = any */
    unsigned lease_ms;                 /* silence before a hold, 0 = 250 */
} emuru_actuator_limits;

/* Streams */
long emuru_topic_advertise(const char *name, size_t message_bytes, unsigned slots, emuru_topic *out);
/* Where the next record goes. Fill it, then publish; nothing is copied. */
void *emuru_topic_loan(emuru_topic *t);
void emuru_topic_publish(emuru_topic *t);

/* Both kinds */
long emuru_topic_subscribe(const char *name, emuru_topic *out);
/* The next unread record (skipping any that were overwritten): 1, or 0. */
int emuru_topic_next(emuru_topic *t, emuru_record *out);
/* The newest record: 1, or 0 if there is none newer than the last one read. */
int emuru_topic_latest(emuru_topic *t, emuru_record *out);
/* Whether `record` is still intact, asked after using its data. */
int emuru_record_valid(const emuru_topic *t, const emuru_record *record);
/* Sleeps until there is an unread record. 1 ready, 0 timeout, < 0 error. */
long emuru_topic_wait(emuru_topic *t, uint64_t timeout_us);
void emuru_topic_close(emuru_topic *t);

/* Commands */
/* The device side: names the actuator, its axes and its hard limits. */
long emuru_actuator_declare(const char *name, unsigned axes, const emuru_actuator_limits *limits, emuru_topic *out);
long emuru_topic_command_open(const char *name, emuru_topic *out);
/* 0 delivered, 1 delivered after being brought inside the envelope,
 * EMURU_EPERM refused, EMURU_EAGAIN too soon, EMURU_EBUSY held by another. */
long emuru_topic_command(emuru_topic *t, const double *values, unsigned axes);
/* Lets go of the actuator now instead of when the lease runs out. */
void emuru_topic_release(emuru_topic *t);
double emuru_command_value(const emuru_record *record, unsigned axis);

/* name, kind, bytes, records, publishers, subscribers, holder: tab-separated. */
long emuru_topic_list(char *out, size_t capacity);
#endif
