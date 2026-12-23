#ifndef EMURU_NET_H
#define EMURU_NET_H
/* Networking through capabilities. A process with the network grant
 * (EMURU_GRANT_NETWORK) opens TCP connections; each connection is its own
 * capability token, and only it can send, receive or close that connection.
 * There are no ambient sockets. */
#include <stddef.h>
#include <stdint.h>

typedef struct { uint64_t token; } emuru_tcp;

typedef struct __attribute__((packed)) {
    uint8_t mac[6], link_up, configured;
    uint8_t address[4], netmask[4], gateway[4];
    uint64_t rx_packets, tx_packets, dropped_packets;
} emuru_net_info;

enum { EMURU_TCP_CONNECTING = 1, EMURU_TCP_OPEN = 2, EMURU_TCP_PEER_CLOSED = 3,
       EMURU_TCP_CLOSED = 4, EMURU_TCP_RESET = 5 };

long emuru_net_info_get(emuru_net_info *out);
/* Starts a connection to address:port and waits up to timeout_ms for it to
 * open. 0 on success (*out holds the connection), < 0 on error. */
long emuru_tcp_connect(const uint8_t address[4], uint16_t port, unsigned timeout_ms, emuru_tcp *out);
/* Sends all of data (waiting for window room); returns length or < 0. */
long emuru_tcp_send_all(emuru_tcp c, const void *data, size_t length);
/* > 0 bytes, 0 end of stream, EMURU_EAGAIN nothing yet, < 0 error. */
long emuru_tcp_recv(emuru_tcp c, void *buffer, size_t length);
/* Sleeps until there is something to receive (or the state changed). The
 * kernel caps one wait at 200 ms. 1 ready, 0 look again. */
long emuru_tcp_wait(emuru_tcp c, uint64_t timeout_us);
/* Accepting: the listener is a capability naming one port. */
typedef struct { uint64_t token; } emuru_tcp_listener;
long emuru_tcp_listen(uint16_t port, emuru_tcp_listener *out);
/* 0 with a connection in *out, EMURU_EAGAIN after timeout_us, < 0 error. */
long emuru_tcp_accept(emuru_tcp_listener l, uint64_t timeout_us, emuru_tcp *out);
void emuru_tcp_unlisten(emuru_tcp_listener l);
long emuru_tcp_status(emuru_tcp c);
void emuru_tcp_close(emuru_tcp c);
/* "10.0.2.2" -> bytes; 0 on success. */
int emuru_parse_ipv4(const char *text, uint8_t out[4]);

#endif
