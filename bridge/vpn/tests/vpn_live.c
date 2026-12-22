/* Integration test against real servers (the vpntest VM, tests/README.md):
 *
 *   vpn_live openvpn PROFILE.ovpn [USER PASSWORD] [--hold SECONDS]
 *   vpn_live softether HOST PORT HUB USER PASSWORD [--hold SECONDS]
 *
 * (SoftEther: any server certificate is accepted, and its SHA-256 printed.)
 *
 * Brings the tunnel up, then through its SOCKS5 server: reads the SSH
 * banner of the server's tunnel address, and downloads
 * http://vpntest.vpn:8080/8m.bin (the name from the pushed DNS), printing
 * its SHA-256. --hold keeps downloading for that long (renegotiation). */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <openssl/evp.h>

#include "mremote/vpn_bridge.h"
#include "socks_client.h"

typedef struct observer {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    int ready, closed;
    mr_vpn_failure failure;
    char detail[256];
    uint16_t port;
    char username[64], password[64], address[64], dns[128], cipher[96];
} observer;

static void on_state(void *context, mr_vpn_state state, mr_vpn_failure failure, const char *detail) {
    observer *o = context;
    pthread_mutex_lock(&o->lock);
    if (state == MR_VPN_STATE_CLOSED) {
        o->closed = 1;
        o->failure = failure;
        strlcpy(o->detail, detail, sizeof o->detail);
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
    strlcpy(o->dns, ready->dns_servers, sizeof o->dns);
    strlcpy(o->cipher, ready->cipher, sizeof o->cipher);
    pthread_cond_broadcast(&o->changed);
    pthread_mutex_unlock(&o->lock);
}

static mr_vpn_tunnel *g_tunnel;

static void on_certificate(void *context, uint64_t id, const uint8_t *der, size_t length, const uint8_t sha256[32]) {
    (void)context;
    (void)der;
    fprintf(stderr, "certificate (%zu bytes) sha256 ", length);
    for (int i = 0; i < 32; i++) fprintf(stderr, "%02x", sha256[i]);
    fprintf(stderr, ": accepted\n");
    mr_vpn_tunnel_respond_certificate(g_tunnel, id, 1);
}

static void on_log(void *context, const char *line) {
    (void)context;
    fprintf(stderr, "  log: %s\n", line);
}

static char *read_file(const char *path, size_t *length) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *text = malloc((size_t)size + 1);
    *length = fread(text, 1, (size_t)size, f);
    fclose(f);
    return text;
}

static int ssh_banner(observer *o, const char *host) {
    int reply;
    int fd = socks_connect(o->port, o->username, o->password, host, 22, &reply);
    if (fd < 0) {
        fprintf(stderr, "ssh %s: SOCKS reply %d\n", host, reply);
        return -1;
    }
    char banner[256] = "";
    ssize_t n = recv(fd, banner, sizeof banner - 1, 0);
    close(fd);
    if (n <= 0) return -1;
    banner[n] = 0;
    banner[strcspn(banner, "\r\n")] = 0;
    fprintf(stderr, "ssh %s: %s\n", host, banner);
    return strncmp(banner, "SSH-", 4) == 0 ? 0 : -1;
}

static int download(observer *o, char digest_hex[65], size_t *bytes) {
    int reply;
    int fd = socks_connect(o->port, o->username, o->password, "vpntest.vpn", 8080, &reply);
    if (fd < 0) {
        fprintf(stderr, "http: SOCKS reply %d\n", reply);
        return -1;
    }
    const char request[] = "GET /8m.bin HTTP/1.0\r\nHost: vpntest.vpn\r\n\r\n";
    send(fd, request, sizeof request - 1, 0);
    EVP_MD_CTX *context = EVP_MD_CTX_new();
    EVP_DigestInit_ex(context, EVP_sha256(), NULL);
    char buffer[65536];
    int in_body = 0;
    char header[4096];
    size_t header_length = 0;
    *bytes = 0;
    for (;;) {
        ssize_t n = recv(fd, buffer, sizeof buffer, 0);
        if (n <= 0) break;
        size_t offset = 0;
        if (!in_body) {
            size_t before = header_length;
            size_t take = (size_t)n < sizeof header - header_length ? (size_t)n : sizeof header - header_length;
            memcpy(header + header_length, buffer, take);
            header_length += take;
            char *end = memmem(header, header_length, "\r\n\r\n", 4);
            if (!end) continue;
            size_t header_end = (size_t)(end - header) + 4;
            offset = header_end - before;  /* where the body starts in this chunk */
            in_body = 1;
        }
        EVP_DigestUpdate(context, buffer + offset, (size_t)n - offset);
        *bytes += (size_t)n - offset;
    }
    close(fd);
    unsigned char digest[32];
    unsigned int length = 0;
    EVP_DigestFinal_ex(context, digest, &length);
    EVP_MD_CTX_free(context);
    for (int i = 0; i < 32; i++) snprintf(digest_hex + i * 2, 3, "%02x", digest[i]);
    return 0;
}

int main(int argc, char **argv) {
    int softether = argc >= 2 && !strcmp(argv[1], "softether");
    if (argc < 3 || (softether && argc < 7)) {
        fprintf(stderr, "usage: vpn_live openvpn PROFILE [USER PASSWORD] [--hold SECONDS]\n"
                        "       vpn_live softether HOST PORT HUB USER PASSWORD [--hold SECONDS]\n");
        return 2;
    }
    int hold = 0;
    const char *user = NULL, *password = NULL;
    for (int i = softether ? 7 : 3; i < argc; i++) {
        if (!strcmp(argv[i], "--hold") && i + 1 < argc) {
            hold = atoi(argv[++i]);
        } else if (!user) {
            user = argv[i];
        } else {
            password = argv[i];
        }
    }
    size_t length = 0;
    char *profile = NULL;
    if (softether) {
        user = argv[5];
        password = argv[6];
    } else if (!(profile = read_file(argv[2], &length))) {
        perror(argv[2]);
        return 2;
    }
    observer o = {0};
    pthread_mutex_init(&o.lock, NULL);
    pthread_cond_init(&o.changed, NULL);
    mr_vpn_config config = {
        .abi_version = MR_VPN_ABI_VERSION,
        .kind = softether ? MR_VPN_KIND_SOFTETHER : MR_VPN_KIND_OPENVPN,
        .openvpn_config = profile,
        .openvpn_config_length = length,
        .host = softether ? argv[2] : NULL,
        .port = softether ? (uint16_t)atoi(argv[3]) : 0,
        .hub = softether ? argv[4] : NULL,
        .username = user,
        .username_length = user ? strlen(user) : 0,
        .password = password,
        .password_length = password ? strlen(password) : 0,
    };
    mr_vpn_callbacks callbacks = {
        .context = &o, .on_state = on_state, .on_ready = on_ready, .on_certificate = on_certificate, .on_log = on_log};
    mr_vpn_tunnel *tunnel = NULL;
    if (mr_vpn_tunnel_create(&config, &callbacks, &tunnel) != MR_VPN_OK ||
        ((g_tunnel = tunnel), mr_vpn_tunnel_start(tunnel)) != MR_VPN_OK) {
        fprintf(stderr, "create/start failed\n");
        return 1;
    }
    pthread_mutex_lock(&o.lock);
    while (!o.ready && !o.closed) pthread_cond_wait(&o.changed, &o.lock);
    pthread_mutex_unlock(&o.lock);
    if (!o.ready) {
        fprintf(stderr, "FAILED: closed %d: %s\n", o.failure, o.detail);
        mr_vpn_tunnel_destroy(tunnel);
        return 1;
    }
    fprintf(stderr, "ready: %s dns %s cipher %s\n", o.address, o.dns, o.cipher);
    int failures = 0;
    char server[64];
    strlcpy(server, o.dns, sizeof server);  /* the DNS server is the server's tunnel address */
    server[strcspn(server, ",")] = 0;
    if (ssh_banner(&o, server) != 0) failures++;
    time_t until = time(NULL) + hold;
    do {
        char digest[65];
        size_t bytes;
        if (download(&o, digest, &bytes) != 0) {
            failures++;
            break;
        }
        fprintf(stderr, "download: %zu bytes, sha256 %s\n", bytes, digest);
        if (bytes != 8u * 1024 * 1024) failures++;
        pthread_mutex_lock(&o.lock);
        int closed = o.closed;
        pthread_mutex_unlock(&o.lock);
        if (closed) {
            fprintf(stderr, "closed during the test: %d %s\n", o.failure, o.detail);
            failures++;
            break;
        }
    } while (time(NULL) < until);
    mr_vpn_statistics statistics;
    mr_vpn_tunnel_statistics(tunnel, &statistics);
    fprintf(stderr, "in %llu out %llu\n", (unsigned long long)statistics.bytes_in, (unsigned long long)statistics.bytes_out);
    mr_vpn_tunnel_destroy(tunnel);
    fprintf(stderr, failures ? "FAILED (%d)\n" : "passed\n", failures);
    return failures ? 1 : 0;
}
