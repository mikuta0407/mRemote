#include "socks_client.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int send_all(int fd, const void *bytes, size_t length) {
    const uint8_t *p = bytes;
    while (length) {
        ssize_t n = send(fd, p, length, 0);
        if (n <= 0) return -1;
        p += n;
        length -= (size_t)n;
    }
    return 0;
}

static int recv_all(int fd, void *bytes, size_t length) {
    uint8_t *p = bytes;
    while (length) {
        ssize_t n = recv(fd, p, length, 0);
        if (n <= 0) return -1;
        p += n;
        length -= (size_t)n;
    }
    return 0;
}

int socks_connect(uint16_t port, const char *username, const char *password, const char *host,
                  uint16_t destination_port, int *reply) {
    *reply = -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct timeval timeout = {.tv_sec = 30};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    struct sockaddr_in address = {.sin_len = sizeof address, .sin_family = AF_INET,
                                  .sin_addr.s_addr = htonl(INADDR_LOOPBACK), .sin_port = htons(port)};
    if (connect(fd, (struct sockaddr *)&address, sizeof address) != 0) goto fail;
    uint8_t greeting[3] = {5, 1, 2};
    uint8_t answer[2];
    if (send_all(fd, greeting, 3) || recv_all(fd, answer, 2) || answer[1] != 2) goto fail;
    uint8_t auth[600];
    size_t u = strlen(username), w = strlen(password), n = 0;
    auth[n++] = 1;
    auth[n++] = (uint8_t)u;
    memcpy(auth + n, username, u);
    n += u;
    auth[n++] = (uint8_t)w;
    memcpy(auth + n, password, w);
    n += w;
    if (send_all(fd, auth, n) || recv_all(fd, answer, 2) || answer[1] != 0) goto fail;
    uint8_t request[300];
    size_t h = strlen(host);
    n = 0;
    request[n++] = 5;
    request[n++] = 1;
    request[n++] = 0;
    request[n++] = 3;
    request[n++] = (uint8_t)h;
    memcpy(request + n, host, h);
    n += h;
    request[n++] = (uint8_t)(destination_port >> 8);
    request[n++] = (uint8_t)destination_port;
    uint8_t response[10];
    if (send_all(fd, request, n) || recv_all(fd, response, 10)) goto fail;
    *reply = response[1];
    if (response[1] != 0) goto fail;
    return fd;
fail:
    close(fd);
    return -1;
}
