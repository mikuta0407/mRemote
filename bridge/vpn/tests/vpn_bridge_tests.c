/* Unit tests that need no server: the engine, the SOCKS5 server, DNS and
 * TCP through lwIP, against the loopback tunnel (MR_VPN_TEST_HOOKS). */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "mremote/vpn_bridge.h"
#include "socks_client.h"

static int failures;
#define CHECK(condition, ...)                                         \
    do {                                                              \
        if (!(condition)) {                                           \
            failures++;                                               \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);      \
            fprintf(stderr, __VA_ARGS__);                             \
            fprintf(stderr, "\n");                                    \
        }                                                             \
    } while (0)

typedef struct observer {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    int ready;
    int closed;
    mr_vpn_failure failure;
    uint16_t port;
    char username[64];
    char password[64];
    char address[64];
} observer;

static void on_state(void *context, mr_vpn_state state, mr_vpn_failure failure, const char *detail) {
    observer *o = context;
    pthread_mutex_lock(&o->lock);
    if (state == MR_VPN_STATE_CLOSED) {
        o->closed = 1;
        o->failure = failure;
        fprintf(stderr, "closed: %d %s\n", failure, detail);
    }
    pthread_cond_broadcast(&o->changed);
    pthread_mutex_unlock(&o->lock);
}

static void on_ready(void *context, const mr_vpn_ready *ready) {
    observer *o = context;
    pthread_mutex_lock(&o->lock);
    o->ready = 1;
    o->port = ready->socks_port;
    strlcpy(o->username, ready->socks_username, sizeof o->username);
    strlcpy(o->password, ready->socks_password, sizeof o->password);
    strlcpy(o->address, ready->address, sizeof o->address);
    pthread_cond_broadcast(&o->changed);
    pthread_mutex_unlock(&o->lock);
}

static void on_log(void *context, const char *line) {
    (void)context;
    fprintf(stderr, "log: %s\n", line);
}

static int wait_ready(observer *o) {
    pthread_mutex_lock(&o->lock);
    while (!o->ready && !o->closed) pthread_cond_wait(&o->changed, &o->lock);
    int ready = o->ready;
    pthread_mutex_unlock(&o->lock);
    return ready;
}

static mr_vpn_tunnel *start_loopback(observer *o) {
    memset(o, 0, sizeof *o);
    pthread_mutex_init(&o->lock, NULL);
    pthread_cond_init(&o->changed, NULL);
    mr_vpn_config config = {.abi_version = MR_VPN_ABI_VERSION, .kind = MR_VPN_KIND_TEST_LOOPBACK};
    mr_vpn_callbacks callbacks = {.context = o, .on_state = on_state, .on_ready = on_ready, .on_log = on_log};
    mr_vpn_tunnel *tunnel = NULL;
    CHECK(mr_vpn_tunnel_create(&config, &callbacks, &tunnel) == MR_VPN_OK, "create");
    CHECK(mr_vpn_tunnel_start(tunnel) == MR_VPN_OK, "start");
    CHECK(wait_ready(o), "ready");
    return tunnel;
}

typedef struct echo_job {
    int fd;
    size_t length;
} echo_job;

static void *writer(void *argument) {
    echo_job *job = argument;
    uint8_t buffer[16384];
    size_t sent = 0;
    while (sent < job->length) {
        size_t chunk = job->length - sent < sizeof buffer ? job->length - sent : sizeof buffer;
        for (size_t i = 0; i < chunk; i++) buffer[i] = (uint8_t)((sent + i) * 31 + 1);
        ssize_t n = send(job->fd, buffer, chunk, 0);
        if (n <= 0) break;
        sent += (size_t)n;
    }
    shutdown(job->fd, SHUT_WR);
    return NULL;
}

static void test_echo(observer *o, size_t length) {
    int reply;
    int fd = socks_connect(o->port, o->username, o->password, "echo.test", 7, &reply);
    CHECK(fd >= 0, "connect to echo.test:7 (reply %d)", reply);
    if (fd < 0) return;
    echo_job job = {fd, length};
    pthread_t thread;
    pthread_create(&thread, NULL, writer, &job);
    size_t received = 0;
    int mismatch = 0;
    uint8_t buffer[16384];
    for (;;) {
        ssize_t n = recv(fd, buffer, sizeof buffer, 0);
        if (n <= 0) break;
        for (ssize_t i = 0; i < n; i++) {
            if (buffer[i] != (uint8_t)((received + (size_t)i) * 31 + 1)) mismatch = 1;
        }
        received += (size_t)n;
    }
    pthread_join(thread, NULL);
    close(fd);
    CHECK(received == length && !mismatch, "echo %zu of %zu bytes, mismatch %d", received, length, mismatch);
}

static void test_bulk(observer *o) {
    int reply;
    int fd = socks_connect(o->port, o->username, o->password, "10.99.0.2", 9, &reply);
    CHECK(fd >= 0, "connect to 10.99.0.2:9 (reply %d)", reply);
    if (fd < 0) return;
    size_t received = 0;
    uint8_t buffer[65536];
    int mismatch = 0;
    for (;;) {
        ssize_t n = recv(fd, buffer, sizeof buffer, 0);
        if (n <= 0) break;
        for (ssize_t i = 0; i < n; i++) {
            size_t at = (received + (size_t)i) % 8192;
            if (buffer[i] != (uint8_t)(at * 7 + 3)) mismatch = 1;
        }
        received += (size_t)n;
        /* A slow reader: flow control must hold the sender back. */
        if (received < 512 * 1024) usleep(2000);
    }
    close(fd);
    CHECK(received == 4u * 1024 * 1024 && !mismatch, "bulk %zu bytes, mismatch %d", received, mismatch);
}

static void test_refusals(observer *o) {
    int reply;
    int fd = socks_connect(o->port, o->username, "wrong", "echo.test", 7, &reply);
    CHECK(fd < 0 && reply == -1, "a wrong password is refused");
    fd = socks_connect(o->port, o->username, o->password, "missing.test", 7, &reply);
    CHECK(fd < 0 && reply == 4, "an unknown name is host unreachable (reply %d)", reply);
    fd = socks_connect(o->port, o->username, o->password, "10.99.0.2", 8, &reply);
    CHECK(fd < 0 && reply == 5, "a closed port is refused (reply %d)", reply);
}

int main(void) {
    observer o;
    mr_vpn_tunnel *tunnel = start_loopback(&o);
    fprintf(stderr, "loopback ready on %u, %s\n", o.port, o.address);
    test_echo(&o, 10);
    test_echo(&o, 3 * 1024 * 1024 + 17);
    test_bulk(&o);
    test_refusals(&o);
    mr_vpn_statistics statistics;
    mr_vpn_tunnel_statistics(tunnel, &statistics);
    fprintf(stderr, "in %llu out %llu\n", (unsigned long long)statistics.bytes_in,
            (unsigned long long)statistics.bytes_out);
    CHECK(statistics.bytes_in > 7u * 1024 * 1024, "bytes in counted");
    mr_vpn_tunnel_destroy(tunnel);
    CHECK(o.closed && o.failure == MR_VPN_FAILURE_STOPPED, "closed as stopped");

    /* A second tunnel after the first: the engine carries on. */
    tunnel = start_loopback(&o);
    test_echo(&o, 1000);
    mr_vpn_tunnel_destroy(tunnel);

    fprintf(stderr, failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
