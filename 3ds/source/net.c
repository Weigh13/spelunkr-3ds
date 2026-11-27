#include "net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define SOC_ALIGN 0x1000
#define SOC_BUFFERSIZE 0x200000   // 2 MB: room for the tape connections (3) plus guide, chat and reactions

static u32* soc_buffer = NULL;

bool net_init(void) {
    soc_buffer = (u32*)memalign(SOC_ALIGN, SOC_BUFFERSIZE);
    if (!soc_buffer) return false;
    if (R_FAILED(socInit(soc_buffer, SOC_BUFFERSIZE))) {
        free(soc_buffer);
        soc_buffer = NULL;
        return false;
    }
    return true;
}

void net_exit(void) {
    if (soc_buffer) {
        socExit();
        free(soc_buffer);
        soc_buffer = NULL;
    }
}

void net_close(int sock) {
    if (sock >= 0) {
        shutdown(sock, SHUT_RDWR);
        close(sock);
    }
}

int net_connect(const char* host, int port) {
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_aton(host, &addr.sin_addr) == 0) {
        struct hostent* he = gethostbyname(host);
        if (!he || !he->h_addr_list[0]) return -1;
        memcpy(&addr.sin_addr, he->h_addr_list[0], sizeof(addr.sin_addr));
    }

    int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (sock < 0) return -1;

    // Non-blocking connect with a 5 second timeout so a wrong IP doesn't hang the app.
    int flags = fcntl(sock, F_GETFL, 0);
    fcntl(sock, F_SETFL, flags | O_NONBLOCK);
    int r = connect(sock, (struct sockaddr*)&addr, sizeof(addr));
    if (r < 0 && errno != EINPROGRESS) { close(sock); return -1; }
    if (r < 0) {
        struct pollfd pfd = { .fd = sock, .events = POLLOUT };
        if (poll(&pfd, 1, 5000) <= 0 || (pfd.revents & (POLLERR | POLLHUP))) { close(sock); return -1; }
    }
    fcntl(sock, F_SETFL, flags & ~O_NONBLOCK);

    int one = 1;
    setsockopt(sock, IPPROTO_TCP, 1 /* TCP_NODELAY */, &one, sizeof(one));
    int rcvbuf = 48 * 1024;      // 64 KiB+ breaks the 3DS socket stack; 48 KiB measured fastest
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &rcvbuf, sizeof(rcvbuf));
    return sock;
}

static bool send_all(int sock, const char* data, size_t len) {
    while (len > 0) {
        ssize_t n = send(sock, data, len, 0);
        if (n <= 0) return false;
        data += n;
        len -= n;
    }
    return true;
}

static bool send_request(int sock, const char* host, int port, const char* method, const char* path, const char* body) {
    char head[512];
    size_t blen = body ? strlen(body) : 0;
    int n = snprintf(head, sizeof(head),
        "%s %s HTTP/1.0\r\nHost: %s:%d\r\nUser-Agent: spelunkr3ds/0.1\r\nConnection: close\r\n"
        "Content-Type: text/plain; charset=utf-8\r\nContent-Length: %u\r\n\r\n",
        method, path, host, port, (unsigned)blen);
    if (n <= 0 || n >= (int)sizeof(head)) return false;
    if (!send_all(sock, head, n)) return false;
    return blen == 0 || send_all(sock, body, blen);
}

// Waits for data with a timeout, then recv()s. Returns bytes, 0 on EOF, -1 on error/timeout.
static ssize_t recv_timeout(int sock, void* buf, size_t len, int timeout_ms) {
    struct pollfd pfd = { .fd = sock, .events = POLLIN };
    int r = poll(&pfd, 1, timeout_ms);
    if (r <= 0) return -1;
    return recv(sock, buf, len, 0);
}

int net_request(const char* host, int port, const char* method, const char* path, const char* body, char** out) {
    *out = NULL;
    int sock = net_connect(host, port);
    if (sock < 0) return -1;
    if (!send_request(sock, host, port, method, path, body)) { net_close(sock); return -1; }

    size_t cap = 16384, len = 0;
    char* buf = malloc(cap);
    if (!buf) { net_close(sock); return -1; }
    for (;;) {
        if (len + 4096 + 1 > cap) {
            if (cap >= 2 * 1024 * 1024) break; // guide/chat are small; refuse runaway responses
            cap *= 2;
            char* nb = realloc(buf, cap);
            if (!nb) break;
            buf = nb;
        }
        ssize_t n = recv_timeout(sock, buf + len, 4096, 8000);
        if (n <= 0) break;
        len += n;
    }
    net_close(sock);
    buf[len] = 0;

    // "HTTP/1.x 200 ..."
    if (len < 12 || strncmp(buf, "HTTP/1.", 7) != 0 || strncmp(buf + 9, "200", 3) != 0) { free(buf); return -1; }
    char* sep = strstr(buf, "\r\n\r\n");
    if (!sep) { free(buf); return -1; }
    sep += 4;
    size_t blen = len - (sep - buf);
    memmove(buf, sep, blen + 1);
    *out = buf;
    return (int)blen;
}

int net_open_stream(const char* host, int port, const char* path, volatile int* cancel) {
    int sock = net_connect(host, port);
    if (sock < 0) return -1;
    if (cancel && *cancel) { net_close(sock); return -1; }
    if (!send_request(sock, host, port, "GET", path, NULL)) { net_close(sock); return -1; }

    // Read headers one byte at a time until the blank line, so the body stays in the socket.
    char head[1024];
    size_t n = 0;
    while (n < sizeof(head) - 1) {
        if (!net_read_full(sock, head + n, 1, 15000, cancel)) { net_close(sock); return -1; }
        n++;
        if (n >= 4 && memcmp(head + n - 4, "\r\n\r\n", 4) == 0) break;
    }
    head[n] = 0;
    if (strncmp(head, "HTTP/1.", 7) != 0 || strncmp(head + 9, "200", 3) != 0) { net_close(sock); return -1; }
    return sock;
}

bool net_read_full(int sock, void* buf, size_t len, int timeout_ms, volatile int* cancel) {
    u8* p = (u8*)buf;
    int waited = 0;
    while (len > 0) {
        if (cancel && *cancel) return false;
        struct pollfd pfd = { .fd = sock, .events = POLLIN };
        int r = poll(&pfd, 1, 250); // short slices so cancel is noticed quickly
        if (r < 0) return false;
        if (r == 0) {
            waited += 250;
            if (waited >= timeout_ms) return false;
            continue;
        }
        ssize_t n = recv(sock, p, len, 0);
        if (n <= 0) return false;
        p += n;
        len -= n;
        waited = 0;
    }
    return true;
}
