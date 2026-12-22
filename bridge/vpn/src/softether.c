/* The SoftEther VPN native client (docs/vpn-design.md 5): TLS to the server,
 * the watermark, hello and login packs over HTTP, then Ethernet frames in
 * blocks over the same TLS stream. The tunnel is L2: lwIP's ARP and DHCP. */
#include "vpn_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include "crypto_util.h"
#include "lookup.h"
#include "lwip/dhcp.h"
#include "lwip/prot/dhcp.h"
#include "softether_pack.h"

extern const unsigned char mr_se_watermark[];
extern const unsigned long mr_se_watermark_size;

#define CLIENT_STRING "mRemote SoftEther Client"
#define CLIENT_VERSION 502
#define CLIENT_BUILD 5192
#define KEEP_ALIVE_MAGIC 0xffffffffu
#define MAX_FRAME 1600
#define MAX_BLOCK 3200
#define MAX_KEEP_ALIVE 512
#define OUT_LIMIT (4 * 1024 * 1024)
#define HANDSHAKE_MS 30000
#define DHCP_MS 20000
#define MAX_NOOPS 64

typedef enum phase {
    PHASE_RESOLVING,
    PHASE_TCP_CONNECTING,
    PHASE_TLS,
    PHASE_CERTIFICATE,  /* waiting for the user's answer */
    PHASE_HELLO,        /* signature sent, waiting for the hello pack */
    PHASE_WELCOME,      /* login sent, waiting for the welcome pack */
    PHASE_TUNNEL,
} phase;

typedef struct softether {
    mr_vpn_tunnel *tunnel;
    phase phase;
    mr_vpn_lookup *lookup;
    int address_index;
    int fd;
    SSL_CTX *context;
    SSL *ssl;
    uint64_t certificate_challenge;
    uint8_t *in;
    size_t in_length, in_capacity;
    uint8_t *out;
    size_t out_length, out_capacity;
    char server_ip[INET6_ADDRSTRLEN];
    char server_string[128];
    uint8_t random[20];
    int noops;
    int64_t deadline;
    /* The data channel. */
    uint32_t timeout_ms;
    int64_t last_received, last_sent;
    int mode;              /* the receiver's state, as in Connection.c */
    uint32_t blocks_left;
    uint32_t want;         /* bytes the current mode needs */
    uint8_t mac[6];
    int dhcp_started;
    int64_t dhcp_deadline;
    char tls_version[48];
} softether;

/* ---- buffers ------------------------------------------------------------ */

static int reserve(uint8_t **bytes, size_t *capacity, size_t needed) {
    if (needed <= *capacity) return 0;
    size_t grown = *capacity ? *capacity : 16384;
    while (grown < needed) grown *= 2;
    uint8_t *p = realloc(*bytes, grown);
    if (!p) return -1;
    *bytes = p;
    *capacity = grown;
    return 0;
}

static int queue_out(softether *s, const void *bytes, size_t length) {
    if (s->out_length + length > OUT_LIMIT) return -1;  /* stuck: drop (TCP inside retransmits) */
    if (reserve(&s->out, &s->out_capacity, s->out_length + length) != 0) return -1;
    memcpy(s->out + s->out_length, bytes, length);
    s->out_length += length;
    return 0;
}

static void consume_in(softether *s, size_t length) {
    memmove(s->in, s->in + length, s->in_length - length);
    s->in_length -= length;
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void put32(uint8_t *p, uint32_t value) {
    p[0] = (uint8_t)(value >> 24);
    p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8);
    p[3] = (uint8_t)value;
}

static const char *ssl_error_text(void) {
    static char text[160];
    unsigned long code = ERR_get_error();
    if (!code) return "TLS failed";
    ERR_error_string_n(code, text, sizeof text);
    ERR_clear_error();
    return text;
}

/* ---- HTTP ------------------------------------------------------------------ */

static int send_http(softether *s, const char *target, const char *content_type, const uint8_t *body,
                     size_t length) {
    char header[512];
    int n = snprintf(header, sizeof header,
                     "POST %s HTTP/1.1\r\n"
                     "Connection: Keep-Alive\r\n"
                     "Content-Length: %zu\r\n"
                     "Content-Type: %s\r\n"
                     "Host: %s\r\n"
                     "Keep-Alive: timeout=15; max=19\r\n"
                     "\r\n",
                     target, length, content_type, s->server_ip);
    if (n <= 0 || (size_t)n >= sizeof header) return -1;
    if (queue_out(s, header, (size_t)n) != 0 || queue_out(s, body, length) != 0) return -1;
    return 0;
}

static int send_pack(softether *s, mr_se_pack_writer *w) {
    /* Random padding, as SoftEther adds. */
    uint8_t padding[512];
    uint32_t pad_length = arc4random_uniform(sizeof padding);
    arc4random_buf(padding, pad_length);
    mr_se_pack_data(w, "pencore", padding, pad_length);
    size_t length = 0;
    const uint8_t *bytes = mr_se_pack_finish(w, &length);
    int status = bytes ? send_http(s, "/vpnsvc/vpn.cgi", "application/octet-stream", bytes, length) : -1;
    mr_se_pack_free(w);
    return status;
}

/* One HTTP response from s->in: 1 with its body in *body, 0 when more bytes
 * are needed, -1 when malformed or not 200. */
static int take_response(softether *s, uint8_t **body, size_t *body_length, int *status_code) {
    uint8_t *end = memmem(s->in, s->in_length, "\r\n\r\n", 4);
    if (!end) {
        if (s->in_length > 64 * 1024) return -1;
        return 0;
    }
    size_t header_length = (size_t)(end - s->in) + 4;
    char header[8192];
    if (header_length >= sizeof header) return -1;
    memcpy(header, s->in, header_length);
    header[header_length] = 0;
    *status_code = 0;
    if (sscanf(header, "HTTP/1.%*d %d", status_code) != 1) return -1;
    size_t content_length = 0;
    int have_length = 0;
    for (char *line = strstr(header, "\r\n"); line; line = strstr(line + 2, "\r\n")) {
        if (!strncasecmp(line + 2, "Content-Length:", 15)) {
            content_length = strtoul(line + 17, NULL, 10);
            have_length = 1;
        }
    }
    if (!have_length || content_length > 1024 * 1024) return -1;
    if (s->in_length < header_length + content_length) return 0;
    *body = malloc(content_length ? content_length : 1);
    if (!*body) return -1;
    memcpy(*body, s->in + header_length, content_length);
    *body_length = content_length;
    consume_in(s, header_length + content_length);
    return 1;
}

/* ---- the handshake ------------------------------------------------------------ */

static void send_signature(softether *s) {
    size_t padding = arc4random_uniform(2000);
    size_t length = mr_se_watermark_size + padding;
    uint8_t *body = malloc(length);
    if (!body) {
        mr_vpn_tunnel_fail(s->tunnel, MR_VPN_FAILURE_PROTOCOL, "out of memory");
        return;
    }
    memcpy(body, mr_se_watermark, mr_se_watermark_size);
    arc4random_buf(body + mr_se_watermark_size, padding);
    int status = send_http(s, "/vpnsvc/connect.cgi", "image/jpeg", body, length);
    free(body);
    if (status != 0) {
        mr_vpn_tunnel_fail(s->tunnel, MR_VPN_FAILURE_PROTOCOL, "could not send the signature");
        return;
    }
    s->phase = PHASE_HELLO;
}

static void send_login(softether *s) {
    mr_vpn_tunnel *t = s->tunnel;
    mr_se_pack_writer w;
    mr_se_pack_begin(&w);
    mr_se_pack_str(&w, "method", "login");
    mr_se_pack_str(&w, "hubname", t->hub);
    mr_se_pack_str(&w, "username", t->username);
    mr_se_pack_int(&w, "authtype", 1);  /* the password, hashed with the server's random */
    uint8_t secure[20];
    mr_se_secure_password(t->username, t->username_length, t->password ? t->password : "", t->password_length,
                          s->random, secure);
    mr_se_pack_data(&w, "secure_password", secure, sizeof secure);
    mr_vpn_wipe(secure, sizeof secure);
    mr_se_pack_str(&w, "client_str", CLIENT_STRING);
    mr_se_pack_int(&w, "client_ver", CLIENT_VERSION);
    mr_se_pack_int(&w, "client_build", CLIENT_BUILD);
    mr_se_pack_str(&w, "hello", CLIENT_STRING);
    mr_se_pack_int(&w, "version", CLIENT_VERSION);
    mr_se_pack_int(&w, "build", CLIENT_BUILD);
    mr_se_pack_int(&w, "protocol", 0);
    mr_se_pack_int(&w, "client_id", 0);
    mr_se_pack_int(&w, "max_connection", 1);
    mr_se_pack_int(&w, "use_encrypt", 1);  /* 0 would send the frames outside TLS */
    mr_se_pack_int(&w, "use_compress", 0);
    mr_se_pack_int(&w, "half_connection", 0);
    mr_se_pack_int(&w, "require_bridge_routing_mode", 0);
    mr_se_pack_int(&w, "require_monitor_mode", 0);
    mr_se_pack_int(&w, "qos", 0);
    uint8_t unique[20];
    arc4random_buf(unique, sizeof unique);
    mr_se_pack_data(&w, "unique_id", unique, sizeof unique);
    mr_se_pack_str(&w, "ClientProductName", CLIENT_STRING);
    mr_se_pack_str(&w, "ServerProductName", s->server_string);
    mr_se_pack_str(&w, "ClientOsName", "iOS");
    mr_se_pack_str(&w, "ServerHostname", t->host);
    mr_se_pack_int(&w, "V_IsWindows", 0);
    mr_se_pack_str(&w, "V_Title", "iOS");
    if (send_pack(s, &w) != 0) {
        mr_vpn_tunnel_fail(t, MR_VPN_FAILURE_PROTOCOL, "could not send the login");
        return;
    }
    s->phase = PHASE_WELCOME;
}

static void fail_with_error(softether *s, uint32_t error) {
    mr_vpn_failure failure = MR_VPN_FAILURE_PROTOCOL;
    const char *what;
    switch (error) {
    case 8: failure = MR_VPN_FAILURE_AUTHENTICATION; what = "the virtual hub does not exist"; break;
    case 9: failure = MR_VPN_FAILURE_AUTHENTICATION; what = "wrong user name or password"; break;
    case 7: failure = MR_VPN_FAILURE_UNSUPPORTED; what = "the server does not take this sign-in"; break;
    case 10: what = "the virtual hub is stopped"; break;
    case 12: failure = MR_VPN_FAILURE_AUTHENTICATION; what = "access denied"; break;
    case 15: case 16: case 20: what = "too many connections"; break;
    case 51: failure = MR_VPN_FAILURE_AUTHENTICATION; what = "an empty password is refused"; break;
    case 87: failure = MR_VPN_FAILURE_UNSUPPORTED; what = "the hub wants a newer client"; break;
    case 109: failure = MR_VPN_FAILURE_AUTHENTICATION; what = "this address is not allowed"; break;
    default: what = "the server refused"; break;
    }
    mr_vpn_tunnel_fail(s->tunnel, failure, "%s (SoftEther error %u)", what, error);
}

static void start_tunnel(softether *s, const uint8_t *pack, size_t length) {
    uint32_t value = 0;
    if (mr_se_pack_get(pack, length, "Redirect", MR_SE_INT, &value, NULL, NULL) == 0 && value) {
        mr_vpn_tunnel_fail(s->tunnel, MR_VPN_FAILURE_UNSUPPORTED, "the server redirects to a cluster member");
        return;
    }
    const uint8_t *key;
    size_t key_length;
    if (mr_se_pack_get(pack, length, "session_name", MR_SE_STR, NULL, NULL, NULL) != 0 ||
        mr_se_pack_get(pack, length, "session_key", MR_SE_DATA, NULL, &key, &key_length) != 0 || key_length != 20) {
        mr_vpn_tunnel_fail(s->tunnel, MR_VPN_FAILURE_PROTOCOL, "the welcome is malformed");
        return;
    }
    uint32_t encrypt = 1, compress = 0;
    mr_se_pack_get(pack, length, "use_encrypt", MR_SE_INT, &encrypt, NULL, NULL);
    mr_se_pack_get(pack, length, "use_compress", MR_SE_INT, &compress, NULL, NULL);
    if (!encrypt || compress) {
        mr_vpn_tunnel_fail(s->tunnel, MR_VPN_FAILURE_UNSUPPORTED, "the server wants %s",
                           !encrypt ? "an unencrypted data channel" : "compression");
        return;
    }
    s->timeout_ms = 20000;
    if (mr_se_pack_get(pack, length, "timeout", MR_SE_INT, &value, NULL, NULL) == 0 && value >= 5000 &&
        value <= 60000) {
        s->timeout_ms = value;
    }
    s->phase = PHASE_TUNNEL;
    s->mode = 0;
    s->want = 4;
    s->last_received = s->last_sent = mr_vpn_now_ms();
    mr_vpn_log(s->tunnel, "signed in to %s, timeout %u ms", s->tunnel->hub, s->timeout_ms);
    arc4random_buf(s->mac, 6);
    s->mac[0] = (uint8_t)((s->mac[0] & 0xfe) | 0x02);  /* unicast, locally administered */
    if (mr_vpn_tunnel_open_l2(s->tunnel, 1500, s->mac) != 0) {
        mr_vpn_tunnel_fail(s->tunnel, MR_VPN_FAILURE_PROTOCOL, "could not make the tunnel's interface");
        return;
    }
    mr_vpn_tunnel_connected(s->tunnel);
    if (dhcp_start(&s->tunnel->netif) != ERR_OK) {
        mr_vpn_tunnel_fail(s->tunnel, MR_VPN_FAILURE_PROTOCOL, "could not start DHCP");
        return;
    }
    s->dhcp_started = 1;
    s->dhcp_deadline = mr_vpn_now_ms() + DHCP_MS;
}

/* The HTTP part: hello, then the welcome (skipping noops). */
static void process_http(softether *s) {
    while (s->tunnel->running && (s->phase == PHASE_HELLO || s->phase == PHASE_WELCOME)) {
        uint8_t *body = NULL;
        size_t length = 0;
        int code = 0;
        int got = take_response(s, &body, &length, &code);
        if (got == 0) return;
        if (got < 0 || code != 200 || mr_se_pack_validate(body, length) != 0) {
            free(body);
            if (code && code != 200) {
                mr_vpn_tunnel_fail(s->tunnel, MR_VPN_FAILURE_PROTOCOL, "the server answered HTTP %d: not a SoftEther VPN server?", code);
            } else {
                mr_vpn_tunnel_fail(s->tunnel, MR_VPN_FAILURE_PROTOCOL, "not a SoftEther VPN server");
            }
            return;
        }
        uint32_t value = 0;
        if (mr_se_pack_get(body, length, "error", MR_SE_INT, &value, NULL, NULL) == 0 && value) {
            free(body);
            fail_with_error(s, value);
            return;
        }
        if (s->phase == PHASE_HELLO) {
            const uint8_t *random, *hello;
            size_t random_length, hello_length;
            if (mr_se_pack_get(body, length, "random", MR_SE_DATA, NULL, &random, &random_length) != 0 ||
                random_length != 20 ||
                mr_se_pack_get(body, length, "hello", MR_SE_STR, NULL, &hello, &hello_length) != 0) {
                free(body);
                mr_vpn_tunnel_fail(s->tunnel, MR_VPN_FAILURE_PROTOCOL, "not a SoftEther VPN server (hello)");
                return;
            }
            memcpy(s->random, random, 20);
            snprintf(s->server_string, sizeof s->server_string, "%.*s", (int)hello_length, (const char *)hello);
            uint32_t build = 0;
            mr_se_pack_get(body, length, "build", MR_SE_INT, &build, NULL, NULL);
            mr_vpn_log(s->tunnel, "server: %s build %u", s->server_string, build);
            free(body);
            send_login(s);
            continue;
        }
        if (mr_se_pack_get(body, length, "noop", MR_SE_INT, &value, NULL, NULL) == 0 && value) {
            free(body);
            if (++s->noops > MAX_NOOPS) {
                mr_vpn_tunnel_fail(s->tunnel, MR_VPN_FAILURE_TIMEOUT, "the server keeps the sign-in waiting");
                return;
            }
            continue;
        }
        start_tunnel(s, body, length);
        free(body);
        /* Anything after the welcome is already the block stream. */
    }
}

/* ---- the data channel ------------------------------------------------------------ */

static void send_keep_alive(softether *s) {
    uint8_t message[8 + 64];
    uint32_t size = arc4random_uniform(64);
    put32(message, KEEP_ALIVE_MAGIC);
    put32(message + 4, size);
    arc4random_buf(message + 8, size);
    if (queue_out(s, message, 8 + size) == 0) s->last_sent = mr_vpn_now_ms();
}

static void process_blocks(softether *s) {
    size_t at = 0;
    while (s->tunnel->running && s->in_length - at >= s->want) {
        const uint8_t *p = s->in + at;
        switch (s->mode) {
        case 0: {
            uint32_t n = get32(p);
            at += 4;
            if (n == KEEP_ALIVE_MAGIC) {
                s->mode = 3;
            } else if (n) {
                s->blocks_left = n;
                s->mode = 1;
            }
            s->want = 4;
            break;
        }
        case 1: {
            uint32_t size = get32(p);
            at += 4;
            if (size > MAX_BLOCK) {
                mr_vpn_tunnel_fail(s->tunnel, MR_VPN_FAILURE_PROTOCOL, "a %u-byte frame", size);
                return;
            }
            s->want = size;
            s->mode = 2;
            if (size) break;
        }
        /* fallthrough: an empty block */
        case 2:
            if (s->want && s->want <= MAX_FRAME) mr_vpn_tunnel_input(s->tunnel, p, s->want);
            at += s->want;
            s->mode = --s->blocks_left ? 1 : 0;
            s->want = 4;
            break;
        case 3: {
            uint32_t size = get32(p);
            at += 4;
            if (size > MAX_KEEP_ALIVE) {
                mr_vpn_tunnel_fail(s->tunnel, MR_VPN_FAILURE_PROTOCOL, "a %u-byte keep-alive", size);
                return;
            }
            s->mode = 4;
            s->want = size;
            if (size) break;
        }
        /* fallthrough */
        case 4:
            at += s->want;
            s->mode = 0;
            s->want = 4;
            break;
        }
    }
    if (at && s->tunnel->running) consume_in(s, at);
}

/* ---- the socket ------------------------------------------------------------------ */

static void after_tls(softether *s);

static void pump(softether *s) {
    mr_vpn_tunnel *t = s->tunnel;
    if (s->phase == PHASE_TLS) {
        int status = SSL_do_handshake(s->ssl);
        if (status != 1) {
            int error = SSL_get_error(s->ssl, status);
            if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) return;
            mr_vpn_tunnel_fail(t, MR_VPN_FAILURE_TLS, "TLS: %s", ssl_error_text());
            return;
        }
        after_tls(s);
        if (!t->running || s->phase == PHASE_CERTIFICATE) return;
    }
    if (s->phase < PHASE_HELLO) return;
    /* Out first, then in. */
    while (s->out_length) {
        int n = SSL_write(s->ssl, s->out, (int)(s->out_length > 65536 ? 65536 : s->out_length));
        if (n <= 0) {
            int error = SSL_get_error(s->ssl, n);
            if (error == SSL_ERROR_WANT_WRITE || error == SSL_ERROR_WANT_READ) break;
            mr_vpn_tunnel_fail(t, s->phase == PHASE_TUNNEL ? MR_VPN_FAILURE_CONNECTION_LOST : MR_VPN_FAILURE_CONNECT,
                               "the server closed the connection");
            return;
        }
        memmove(s->out, s->out + n, s->out_length - (size_t)n);
        s->out_length -= (size_t)n;
    }
    for (int turns = 0; turns < 64 && t->running; turns++) {
        if (reserve(&s->in, &s->in_capacity, s->in_length + 16384) != 0) return;
        int n = SSL_read(s->ssl, s->in + s->in_length, 16384);
        if (n <= 0) {
            int error = SSL_get_error(s->ssl, n);
            if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) break;
            if (s->phase == PHASE_TUNNEL) {
                mr_vpn_tunnel_fail(t, MR_VPN_FAILURE_CONNECTION_LOST, "the server closed the connection");
            } else {
                mr_vpn_tunnel_fail(t, MR_VPN_FAILURE_PROTOCOL, "the server closed the connection during the sign-in");
            }
            return;
        }
        s->in_length += (size_t)n;
        s->last_received = mr_vpn_now_ms();
        if (s->phase != PHASE_TUNNEL) process_http(s);
        if (s->phase == PHASE_TUNNEL) process_blocks(s);
    }
}

static void after_tls(softether *s) {
    snprintf(s->tls_version, sizeof s->tls_version, "%s", SSL_get_version(s->ssl));
    X509 *leaf = SSL_get1_peer_certificate(s->ssl);
    if (!leaf) {
        mr_vpn_tunnel_fail(s->tunnel, MR_VPN_FAILURE_CERTIFICATE, "the server sent no certificate");
        return;
    }
    unsigned char *der = NULL;
    int length = i2d_X509(leaf, &der);
    X509_free(leaf);
    if (length <= 0) {
        mr_vpn_tunnel_fail(s->tunnel, MR_VPN_FAILURE_CERTIFICATE, "the server certificate cannot be read");
        return;
    }
    uint8_t digest[32];
    mr_vpn_sha256(der, (size_t)length, digest);
    if (s->tunnel->has_trusted_sha256) {
        OPENSSL_free(der);
        if (memcmp(digest, s->tunnel->trusted_sha256, 32) != 0) {
            mr_vpn_tunnel_fail(s->tunnel, MR_VPN_FAILURE_CERTIFICATE, "the server certificate is not the one accepted before");
            return;
        }
        send_signature(s);
        return;
    }
    s->phase = PHASE_CERTIFICATE;
    s->certificate_challenge = mr_vpn_tunnel_ask_certificate(s->tunnel, der, (size_t)length);
    OPENSSL_free(der);
}

static void close_socket(softether *s) {
    if (s->ssl) SSL_free(s->ssl);
    s->ssl = NULL;
    if (s->fd >= 0) close(s->fd);
    s->fd = -1;
}

static void connect_next(softether *s);

static void on_socket(void *context, int fd, short revents) {
    softether *s = context;
    if (s->phase == PHASE_TCP_CONNECTING) {
        if (!(revents & (POLLOUT | POLLERR | POLLHUP))) return;
        int error = 0;
        socklen_t length = sizeof error;
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length);
        if (error) {
            mr_vpn_log(s->tunnel, "%s: %s", s->server_ip, strerror(error));
            close_socket(s);
            s->address_index++;
            connect_next(s);
            return;
        }
        s->ssl = SSL_new(s->context);
        if (!s->ssl || SSL_set_fd(s->ssl, fd) != 1) {
            mr_vpn_tunnel_fail(s->tunnel, MR_VPN_FAILURE_TLS, "TLS: %s", ssl_error_text());
            return;
        }
        SSL_set_mode(s->ssl, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
        struct in6_addr ignored;
        if (inet_pton(AF_INET, s->tunnel->host, &ignored) != 1 && inet_pton(AF_INET6, s->tunnel->host, &ignored) != 1) {
            SSL_set_tlsext_host_name(s->ssl, s->tunnel->host);
        }
        SSL_set_connect_state(s->ssl);
        s->phase = PHASE_TLS;
    }
    pump(s);
}

static void connect_next(softether *s) {
    socklen_t length = 0;
    const struct sockaddr_storage *address = mr_vpn_lookup_address(s->lookup, s->address_index, &length);
    if (!address) {
        mr_vpn_tunnel_fail(s->tunnel, MR_VPN_FAILURE_CONNECT, "could not connect to %s:%u", s->tunnel->host,
                           s->tunnel->port);
        return;
    }
    if (address->ss_family == AF_INET) {
        inet_ntop(AF_INET, &((const struct sockaddr_in *)address)->sin_addr, s->server_ip, sizeof s->server_ip);
    } else {
        inet_ntop(AF_INET6, &((const struct sockaddr_in6 *)address)->sin6_addr, s->server_ip, sizeof s->server_ip);
    }
    s->fd = socket(address->ss_family, SOCK_STREAM, 0);
    if (s->fd < 0) {
        mr_vpn_tunnel_fail(s->tunnel, MR_VPN_FAILURE_CONNECT, "%s", strerror(errno));
        return;
    }
    fcntl(s->fd, F_SETFL, fcntl(s->fd, F_GETFL) | O_NONBLOCK);
    fcntl(s->fd, F_SETFD, FD_CLOEXEC);
    int one = 1;
    setsockopt(s->fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    setsockopt(s->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    if (connect(s->fd, (const struct sockaddr *)address, length) != 0 && errno != EINPROGRESS) {
        mr_vpn_log(s->tunnel, "%s: %s", s->server_ip, strerror(errno));
        close_socket(s);
        s->address_index++;
        connect_next(s);
        return;
    }
    s->phase = PHASE_TCP_CONNECTING;
}

static void on_lookup(void *context, int fd, short revents) {
    softether *s = context;
    if (s->phase != PHASE_RESOLVING) return;
    if (mr_vpn_lookup_count(s->lookup) == 0) {
        mr_vpn_tunnel_fail(s->tunnel, MR_VPN_FAILURE_RESOLVE, "%s: %s", s->tunnel->host, mr_vpn_lookup_error(s->lookup));
        return;
    }
    connect_next(s);
}

/* ---- DHCP's DNS servers (lwipopts.h LWIP_HOOK_DHCP_PARSE_OPTION) ------------------ */

void mr_vpn_dhcp_option(struct netif *netif, uint8_t message_type, uint8_t option, uint8_t length,
                        struct pbuf *packet, uint16_t offset) {
    if (option != DHCP_OPTION_DNS_SERVER || message_type != DHCP_ACK || length < 4) return;
    mr_vpn_tunnel *tunnel = netif->state;
    for (uint16_t at = 0; at + 4 <= length; at += 4) {
        uint32_t raw = 0;
        if (pbuf_copy_partial(packet, &raw, 4, (u16_t)(offset + at)) != 4) return;
        ip_addr_t server;
        ip_addr_set_ip4_u32(&server, raw);
        mr_vpn_tunnel_add_dns(tunnel, &server);
    }
}

/* ---- the operations ------------------------------------------------------------------ */

static int softether_start(mr_vpn_tunnel *tunnel) {
    if (!tunnel->host || !tunnel->host[0] || !tunnel->hub || !tunnel->hub[0] || !tunnel->username) {
        mr_vpn_tunnel_fail(tunnel, MR_VPN_FAILURE_CONFIGURATION, "a SoftEther VPN needs a server, a hub and a user name");
        return -1;
    }
    softether *s = calloc(1, sizeof *s);
    if (!s) {
        mr_vpn_tunnel_fail(tunnel, MR_VPN_FAILURE_PROTOCOL, "out of memory");
        return -1;
    }
    tunnel->protocol = s;
    s->tunnel = tunnel;
    s->fd = -1;
    s->context = SSL_CTX_new(TLS_client_method());
    if (!s->context) {
        mr_vpn_tunnel_fail(tunnel, MR_VPN_FAILURE_TLS, "TLS: %s", ssl_error_text());
        return -1;
    }
    SSL_CTX_set_min_proto_version(s->context, TLS1_2_VERSION);
    /* The certificate is checked by its pin, not by a CA: such servers mostly
     * have a self-signed one. */
    SSL_CTX_set_verify(s->context, SSL_VERIFY_NONE, NULL);
    s->deadline = mr_vpn_now_ms() + HANDSHAKE_MS;
    s->lookup = mr_vpn_lookup_start(tunnel->host, tunnel->port ? tunnel->port : 443, SOCK_STREAM);
    if (!s->lookup) {
        mr_vpn_tunnel_fail(tunnel, MR_VPN_FAILURE_RESOLVE, "could not look up %s", tunnel->host);
        return -1;
    }
    s->phase = PHASE_RESOLVING;
    snprintf(tunnel->cipher, sizeof tunnel->cipher, "SoftEther");
    return 0;
}

static void softether_add_fds(mr_vpn_tunnel *tunnel, mr_vpn_poll_set *set) {
    softether *s = tunnel->protocol;
    if (!s) return;
    if (s->phase == PHASE_RESOLVING) {
        mr_vpn_poll_add(set, mr_vpn_lookup_fd(s->lookup), POLLIN, on_lookup, s);
        return;
    }
    if (s->fd < 0 || s->phase == PHASE_CERTIFICATE) return;
    short events = POLLIN;
    if (s->phase == PHASE_TCP_CONNECTING || s->out_length) events |= POLLOUT;
    if (s->phase == PHASE_TLS && s->ssl && SSL_want_write(s->ssl)) events |= POLLOUT;
    mr_vpn_poll_add(set, s->fd, events, on_socket, s);
}

static int64_t softether_next_deadline(mr_vpn_tunnel *tunnel) {
    softether *s = tunnel->protocol;
    if (!s) return MR_VPN_FOREVER;
    if (s->phase == PHASE_CERTIFICATE) return MR_VPN_FOREVER;
    if (s->phase != PHASE_TUNNEL) return s->deadline;
    int64_t deadline = s->last_sent + s->timeout_ms / 4;
    int64_t dead = s->last_received + (int64_t)s->timeout_ms * 2;
    if (dead < deadline) deadline = dead;
    if (!tunnel->ready && s->dhcp_deadline < deadline) deadline = s->dhcp_deadline;
    if (!tunnel->ready) {
        int64_t poll_dhcp = mr_vpn_now_ms() + 100;
        if (poll_dhcp < deadline) deadline = poll_dhcp;
    }
    return deadline;
}

static void softether_on_time(mr_vpn_tunnel *tunnel, int64_t now) {
    softether *s = tunnel->protocol;
    if (!s) return;
    if (s->phase == PHASE_CERTIFICATE) return;
    if (s->phase != PHASE_TUNNEL) {
        if (now >= s->deadline) {
            mr_vpn_tunnel_fail(tunnel, s->phase <= PHASE_TCP_CONNECTING ? MR_VPN_FAILURE_CONNECT : MR_VPN_FAILURE_TIMEOUT,
                               "no SoftEther connection within %d seconds", HANDSHAKE_MS / 1000);
        }
        return;
    }
    if (now >= s->last_received + (int64_t)s->timeout_ms * 2) {
        mr_vpn_tunnel_fail(tunnel, MR_VPN_FAILURE_CONNECTION_LOST, "the server stopped answering");
        return;
    }
    if (now >= s->last_sent + s->timeout_ms / 4) {
        send_keep_alive(s);
        pump(s);
        if (!tunnel->running) return;
    }
    if (!tunnel->ready && s->dhcp_started) {
        if (dhcp_supplied_address(&tunnel->netif)) {
            const ip4_addr_t *address = netif_ip4_addr(&tunnel->netif);
            const ip4_addr_t *netmask = netif_ip4_netmask(&tunnel->netif);
            char text[IP4ADDR_STRLEN_MAX];
            ip4addr_ntoa_r(address, text, sizeof text);
            int prefix = 0;
            for (uint32_t mask = lwip_ntohl(ip4_addr_get_u32(netmask)); mask & 0x80000000u; mask <<= 1) prefix++;
            snprintf(tunnel->address, sizeof tunnel->address, "%s/%d", text, prefix);
            snprintf(tunnel->cipher, sizeof tunnel->cipher, "SoftEther (%s)", s->tls_version);
            mr_vpn_tunnel_ready(tunnel);
        } else if (now >= s->dhcp_deadline) {
            mr_vpn_tunnel_fail(tunnel, MR_VPN_FAILURE_PROTOCOL,
                               "no address from DHCP: turn on SecureNAT or a DHCP server on the hub");
        }
    }
}

static void softether_output(mr_vpn_tunnel *tunnel, struct pbuf *packet) {
    softether *s = tunnel->protocol;
    if (!s || s->phase != PHASE_TUNNEL || packet->tot_len > MAX_FRAME) return;
    uint8_t message[8 + MAX_FRAME];
    put32(message, 1);
    put32(message + 4, packet->tot_len);
    pbuf_copy_partial(packet, message + 8, packet->tot_len, 0);
    if (queue_out(s, message, 8 + (size_t)packet->tot_len) != 0) return;
    s->last_sent = mr_vpn_now_ms();
    /* Sent when the socket is writable, from the engine's poll. */
}

static void softether_certificate_answer(mr_vpn_tunnel *tunnel, uint64_t challenge_id, int accept) {
    softether *s = tunnel->protocol;
    if (!s || s->phase != PHASE_CERTIFICATE || challenge_id != s->certificate_challenge) return;
    if (!accept) {
        mr_vpn_tunnel_fail(tunnel, MR_VPN_FAILURE_CERTIFICATE, "the server certificate was not accepted");
        return;
    }
    s->deadline = mr_vpn_now_ms() + HANDSHAKE_MS;
    send_signature(s);
    if (tunnel->running) pump(s);
}

static void softether_close(mr_vpn_tunnel *tunnel) {
    softether *s = tunnel->protocol;
    if (!s) return;
    close_socket(s);
    mr_vpn_lookup_free(s->lookup);
    SSL_CTX_free(s->context);
    if (s->in) mr_vpn_wipe(s->in, s->in_capacity);
    if (s->out) mr_vpn_wipe(s->out, s->out_capacity);
    free(s->in);
    free(s->out);
    mr_vpn_wipe(s, sizeof *s);
    free(s);
    tunnel->protocol = NULL;
}

const mr_vpn_protocol_ops mr_vpn_softether_ops = {
    .name = "softether",
    .start = softether_start,
    .add_fds = softether_add_fds,
    .next_deadline = softether_next_deadline,
    .on_time = softether_on_time,
    .output = softether_output,
    .on_certificate_answer = softether_certificate_answer,
    .close = softether_close,
};
