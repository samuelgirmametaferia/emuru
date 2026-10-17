/* get - download a file over HTTP.
 *
 *   get http://10.0.2.2:8000/hello.c          saves ./hello.c
 *   get http://10.0.2.2:8000/hello.c -o x.c   saves ./x.c
 *
 * Opens one TCP connection (a capability the kernel issues only because this
 * process was granted the network), sends an HTTP/1.0 GET and writes the body
 * to the file. Hosts are IPv4 addresses for now (no DNS yet).
 */
#include "cu.h"
#include <stdlib.h>
#include <string.h>
#include <emuru/net.h>

int main(int argc, char **argv) {
    static const char usage[] = "usage: get http://ADDRESS[:PORT]/PATH [-o FILE]\n";
    if (cu_help(argc, argv, usage)) return 0;
    if (argc < 2 || strncmp(argv[1], "http://", 7)) { fputs(usage, stderr); return 2; }
    const char *out_name = 0;
    for (int i = 2; i + 1 < argc; ++i) if (!strcmp(argv[i], "-o")) out_name = argv[i + 1];
    /* Split http://host[:port]/path */
    char host[64];
    const char *h = argv[1] + 7, *slash = strchr(h, '/');
    const char *path = slash ? slash : "/";
    size_t host_len = slash ? (size_t)(slash - h) : strlen(h);
    if (host_len >= sizeof(host)) { cu_error("get", "host too long"); return 2; }
    memcpy(host, h, host_len);
    host[host_len] = 0;
    uint16_t port = 80;
    char *colon = strchr(host, ':');
    if (colon) { *colon = 0; port = (uint16_t)atoi(colon + 1); }
    uint8_t address[4];
    if (emuru_parse_ipv4(host, address)) { cu_error("get", "%s: use an IPv4 address (no DNS yet)", host); return 2; }
    if (!out_name) {
        const char *base = strrchr(path, '/');
        out_name = base && base[1] ? base + 1 : "index.html";
    }
    char out_path[256];
    if (cu_resolve(out_name, out_path, sizeof(out_path))) { cu_error("get", "%s: path too long", out_name); return 1; }

    emuru_tcp c;
    long r = emuru_tcp_connect(address, port, 5000, &c);
    if (r == EMURU_EPERM) { cu_error("get", "this program was not granted the network"); return 1; }
    if (r < 0) { cu_error("get", "cannot connect to %s:%u (%ld)", host, port, r); return 1; }
    char request[512];
    int n = snprintf(request, sizeof(request), "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: emuru-get\r\nConnection: close\r\n\r\n", path, host);
    if (emuru_tcp_send_all(c, request, (size_t)n) < 0) { cu_error("get", "send failed"); emuru_tcp_close(c); return 1; }

    /* Read the whole response (headers + body), then split. */
    size_t cap = 65536, len = 0;
    char *data = malloc(cap);
    uint64_t idle_since = emuru_time_us();
    while (data) {
        if (len + 4096 > cap) { char *grown = realloc(data, cap * 2); if (!grown) break; data = grown; cap *= 2; }
        long got = emuru_tcp_recv(c, data + len, 4096);
        if (got > 0) { len += (size_t)got; idle_since = emuru_time_us(); continue; }
        if (got == 0) break;                                   /* server closed: done */
        if (got != EMURU_EAGAIN) { cu_error("get", "connection lost (%ld)", got); break; }
        if (emuru_time_us() - idle_since > 10000000) { cu_error("get", "timed out"); break; }
        emuru_sleep_us(1000);
    }
    emuru_tcp_close(c);
    if (!data) { cu_error("get", "out of memory"); return 1; }
    char *body = 0;
    for (size_t i = 0; i + 3 < len; ++i)
        if (data[i] == '\r' && data[i + 1] == '\n' && data[i + 2] == '\r' && data[i + 3] == '\n') { body = data + i + 4; break; }
    if (!body) { cu_error("get", "no HTTP response"); free(data); return 1; }
    int status = 0;
    if (len > 12 && !strncmp(data, "HTTP/1.", 7)) status = atoi(data + 9);
    if (status != 200) {
        char *eol = strchr(data, '\r');
        if (eol) *eol = 0;
        cu_error("get", "server said: %s", data);
        free(data);
        return 1;
    }
    size_t body_len = len - (size_t)(body - data);
    if (cu_write_file(out_path, body, body_len, 0) < 0) { cu_error("get", "%s: %s", out_path, cu_reason()); free(data); return 1; }
    printf("saved %s (%zu bytes) from %s:%u%s\n", out_path, body_len, host, port, path);
    free(data);
    return 0;
}
