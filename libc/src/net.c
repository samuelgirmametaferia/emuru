/* Capability networking (see <emuru/net.h>). */
#include <emuru/net.h>
#include <emuru/bootstrap.h>
#include <emuru/object.h>
#include <emuru/syscall.h>

enum { NET_INFO = 1, NET_CONNECT = 2, NET_SEND = 3, NET_RECV = 4, NET_CLOSE = 5, NET_STATUS = 6 };
#define NETWORK_RECV_RIGHT (1ull << 2)
#define NETWORK_CONNECT_RIGHT (1ull << 4)
#define TCP_SEND_RIGHT 1ull
#define TCP_RECV_RIGHT 2ull
#define TCP_CLOSE_RIGHT 4ull

static uint64_t principal(void) { return emuru_env()->principal; }

long emuru_net_info_get(emuru_net_info *out) {
    const emuru_environment *env = emuru_env();
    if (!env->network) return EMURU_EPERM;
    return emuru_syscall(SYS_NET, env->network, NET_INFO, NETWORK_RECV_RIGHT, out, sizeof(*out), principal());
}

long emuru_tcp_status(emuru_tcp c) {
    uint8_t unused = 0;
    return emuru_syscall(SYS_NET, c.token, NET_STATUS, TCP_RECV_RIGHT, &unused, 0, principal());
}

long emuru_tcp_connect(const uint8_t address[4], uint16_t port, unsigned timeout_ms, emuru_tcp *out) {
    const emuru_environment *env = emuru_env();
    if (!env->network) return EMURU_EPERM;
    uint8_t target[6] = { address[0], address[1], address[2], address[3], (uint8_t)(port >> 8), (uint8_t)port };
    long token = emuru_syscall(SYS_NET, env->network, NET_CONNECT, NETWORK_CONNECT_RIGHT, target, sizeof(target), principal());
    if (token < 0) return token;
    out->token = (uint64_t)token;
    uint64_t deadline = emuru_time_us() + (uint64_t)timeout_ms * 1000;
    for (;;) {
        long state = emuru_tcp_status(*out);
        if (state == EMURU_TCP_OPEN || state == EMURU_TCP_PEER_CLOSED) return 0;
        if (state < 0 || state == EMURU_TCP_RESET || state == EMURU_TCP_CLOSED || emuru_time_us() > deadline) {
            emuru_tcp_close(*out);
            return state < 0 ? state : EMURU_EPIPE;
        }
        emuru_sleep_us(2000);
    }
}

long emuru_tcp_send_all(emuru_tcp c, const void *data, size_t length) {
    const uint8_t *p = data;
    size_t done = 0;
    while (done < length) {
        size_t chunk = length - done > 4096 ? 4096 : length - done;
        long n = emuru_syscall(SYS_NET, c.token, NET_SEND, TCP_SEND_RIGHT, (void *)(p + done), chunk, principal());
        if (n == EMURU_EAGAIN) { emuru_sleep_us(2000); continue; }
        if (n < 0) return n;
        done += (size_t)n;
    }
    return (long)done;
}

long emuru_tcp_recv(emuru_tcp c, void *buffer, size_t length) {
    if (length > 4096) length = 4096;
    /* The kernel copies only into mapped pages; fresh heap is mapped on first
     * touch, so touch every page of the target before asking. */
    volatile char *p = buffer;
    for (size_t i = 0; i < length; i += 4096) p[i] = p[i];
    if (length) p[length - 1] = p[length - 1];
    return emuru_syscall(SYS_NET, c.token, NET_RECV, TCP_RECV_RIGHT, buffer, length, principal());
}

void emuru_tcp_close(emuru_tcp c) {
    uint8_t unused = 0;
    emuru_syscall(SYS_NET, c.token, NET_CLOSE, TCP_CLOSE_RIGHT, &unused, 0, principal());
    emuru_object_close(c.token);
}

int emuru_parse_ipv4(const char *text, uint8_t out[4]) {
    for (int i = 0; i < 4; ++i) {
        unsigned v = 0, digits = 0;
        while (*text >= '0' && *text <= '9') { v = v * 10 + (unsigned)(*text++ - '0'); ++digits; }
        if (!digits || v > 255) return -1;
        out[i] = (uint8_t)v;
        if (i < 3 && *text++ != '.') return -1;
    }
    return *text ? -1 : 0;
}
