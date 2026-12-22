/* The tunnel's SOCKS5 server on the loopback (RFC 1928, CONNECT only, with
 * RFC 1929 user name/password auth against random credentials). Each
 * connection is relayed to a lwIP TCP connection bound to the tunnel's
 * netif, with flow control both ways: what the app has not read is not
 * acknowledged to the remote (tcp_recved), and what lwIP cannot take yet
 * is not read from the app's socket. */
#include "vpn_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "lwip/tcp.h"

#define HANDSHAKE_TIMEOUT_MS 10000
#define CONNECT_TIMEOUT_MS 20000
#define UP_CAPACITY (64 * 1024)

typedef enum client_state {
    C_GREETING,
    C_AUTH,
    C_REQUEST,
    C_RESOLVING,
    C_CONNECTING,
    C_RELAY,
    C_CLOSING,  /* sending a refusal, then closing */
    C_DEAD,
} client_state;

typedef struct client {
    struct client *next;
    mr_vpn_socks *socks;
    int fd;
    client_state state;
    int64_t deadline;
    uint8_t in[600];  /* handshake bytes */
    size_t in_length;
    uint8_t reply[32];
    size_t reply_length;
    size_t reply_sent;
    int close_after_reply;
    void *query;
    uint16_t port;
    struct tcp_pcb *pcb;
    /* App → VPN. */
    uint8_t *up;
    size_t up_length;
    int app_eof;      /* the app closed its side */
    int sent_fin;
    /* VPN → app. */
    struct pbuf *down;
    size_t down_offset;
    int remote_eof;   /* the remote closed its side */
    int app_shut;     /* SHUT_WR done on the app's socket */
    int doomed;       /* to be closed outside lwIP's callbacks */
} client;

struct mr_vpn_socks {
    mr_vpn_tunnel *tunnel;
    int listener;
    char username[33];
    char password[33];
    client *clients;
};

static void random_token(char out[33]) {
    static const char alphabet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    for (int i = 0; i < 32; i++) out[i] = alphabet[arc4random_uniform(sizeof alphabet - 1)];
    out[32] = 0;
}

static int set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return -1;
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    return 0;
}

mr_vpn_socks *mr_vpn_socks_open(mr_vpn_tunnel *tunnel, uint16_t *out_port, char username[33], char password[33]) {
    mr_vpn_socks *socks = calloc(1, sizeof *socks);
    if (!socks) return NULL;
    socks->tunnel = tunnel;
    socks->listener = socket(AF_INET, SOCK_STREAM, 0);
    if (socks->listener < 0) goto fail;
    set_nonblocking(socks->listener);
    struct sockaddr_in address = {
        .sin_len = sizeof address,
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
        .sin_port = 0,
    };
    if (bind(socks->listener, (struct sockaddr *)&address, sizeof address) != 0) goto fail;
    if (listen(socks->listener, 16) != 0) goto fail;
    socklen_t length = sizeof address;
    if (getsockname(socks->listener, (struct sockaddr *)&address, &length) != 0) goto fail;
    *out_port = ntohs(address.sin_port);
    random_token(socks->username);
    random_token(socks->password);
    memcpy(username, socks->username, 33);
    memcpy(password, socks->password, 33);
    return socks;
fail:
    if (socks->listener >= 0) close(socks->listener);
    free(socks);
    return NULL;
}

/* ---- closing ------------------------------------------------------------ */

/* Inside a lwIP callback a pcb must not be closed (lwIP may still use it):
 * the client is closed on the engine's next turn instead. */
static int in_lwip;

static void detach_pcb(client *c) {
    if (!c->pcb || in_lwip) return;
    tcp_arg(c->pcb, NULL);
    tcp_recv(c->pcb, NULL);
    tcp_sent(c->pcb, NULL);
    tcp_err(c->pcb, NULL);
    tcp_poll(c->pcb, NULL, 0);
    if (tcp_close(c->pcb) != ERR_OK) tcp_abort(c->pcb);
    c->pcb = NULL;
}

static void kill_client(client *c) {
    if (c->state == C_DEAD) return;
    if (in_lwip) {
        c->doomed = 1;
        return;
    }
    if (c->query) {
        mr_vpn_dns_cancel(c->socks->tunnel->dns, c->query);
        c->query = NULL;
    }
    if (c->state == C_RELAY) atomic_fetch_sub(&c->socks->tunnel->connections, 1);
    detach_pcb(c);
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    if (c->down) pbuf_free(c->down);
    c->down = NULL;
    free(c->up);
    c->up = NULL;
    c->state = C_DEAD;
}

static void reap(mr_vpn_socks *socks) {
    for (client *c = socks->clients; c; c = c->next) {
        if (c->doomed) kill_client(c);
    }
    for (client **link = &socks->clients; *link;) {
        client *c = *link;
        if (c->state == C_DEAD) {
            *link = c->next;
            free(c);
        } else {
            link = &c->next;
        }
    }
}

void mr_vpn_socks_close(mr_vpn_socks *socks) {
    if (!socks) return;
    for (client *c = socks->clients; c; c = c->next) kill_client(c);
    reap(socks);
    if (socks->listener >= 0) close(socks->listener);
    mr_vpn_wipe(socks->password, sizeof socks->password);
    free(socks);
}

/* ---- replies ------------------------------------------------------------ */

static void send_pending_reply(client *c) {
    while (c->reply_sent < c->reply_length) {
        ssize_t n = send(c->fd, c->reply + c->reply_sent, c->reply_length - c->reply_sent, 0);
        if (n > 0) {
            c->reply_sent += (size_t)n;
        } else if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
            return;
        } else {
            kill_client(c);
            return;
        }
    }
    c->reply_length = c->reply_sent = 0;
    if (c->close_after_reply) kill_client(c);
}

static void detach_pcb(client *c);

static void reply(client *c, const uint8_t *bytes, size_t length, int then_close) {
    memcpy(c->reply, bytes, length);
    c->reply_length = length;
    c->reply_sent = 0;
    c->close_after_reply = then_close;
    if (then_close) {
        detach_pcb(c);
        c->state = C_CLOSING;
        c->deadline = mr_vpn_now_ms() + 5000;
    }
    send_pending_reply(c);
}

/* A CONNECT reply; the bound address is not meaningful here. */
static void reply_request(client *c, uint8_t code) {
    const uint8_t bytes[10] = {5, code, 0, 1, 0, 0, 0, 0, 0, 0};
    reply(c, bytes, sizeof bytes, code != 0);
}

static uint8_t socks_code(err_t error) {
    switch (error) {
    case ERR_RST: return 5;    /* refused */
    case ERR_RTE: return 3;    /* network unreachable */
    case ERR_TIMEOUT: return 4;
    default: return 1;
    }
}

/* ---- relaying ------------------------------------------------------------ */

static void push_up(client *c) {
    if (!c->pcb || c->state != C_RELAY) return;
    size_t sent = 0;
    while (sent < c->up_length) {
        size_t room = tcp_sndbuf(c->pcb);
        if (room == 0 || tcp_sndqueuelen(c->pcb) >= TCP_SND_QUEUELEN - 4) break;
        size_t chunk = c->up_length - sent;
        if (chunk > room) chunk = room;
        if (chunk > 0xffff) chunk = 0xffff;
        err_t error = tcp_write(c->pcb, c->up + sent, (u16_t)chunk, TCP_WRITE_FLAG_COPY);
        if (error == ERR_MEM) break;
        if (error != ERR_OK) {
            kill_client(c);
            return;
        }
        sent += chunk;
    }
    if (sent) {
        memmove(c->up, c->up + sent, c->up_length - sent);
        c->up_length -= sent;
        tcp_output(c->pcb);
    }
    if (c->app_eof && c->up_length == 0 && !c->sent_fin) {
        c->sent_fin = 1;
        tcp_shutdown(c->pcb, 0, 1);
    }
}

static void maybe_finish(client *c) {
    if (c->state != C_RELAY) return;
    if (c->app_eof && c->sent_fin && c->remote_eof && c->app_shut) kill_client(c);
}

static void push_down(client *c) {
    if (c->fd < 0) return;
    size_t written = 0;
    while (c->down) {
        struct pbuf *head = c->down;
        size_t available = head->len - c->down_offset;
        ssize_t n = send(c->fd, (uint8_t *)head->payload + c->down_offset, available, 0);
        if (n < 0) {
            if (errno == EAGAIN || errno == EINTR) break;
            kill_client(c);
            return;
        }
        written += (size_t)n;
        c->down_offset += (size_t)n;
        if (c->down_offset < head->len) break;
        c->down = head->next;
        if (c->down) pbuf_ref(c->down);
        pbuf_free(head);
        c->down_offset = 0;
    }
    if (written && c->pcb) {
        mr_vpn_count_in(c->socks->tunnel, written);
        size_t left = written;
        while (left) {
            u16_t piece = left > 0xffff ? 0xffff : (u16_t)left;
            tcp_recved(c->pcb, piece);
            left -= piece;
        }
    }
    if (!c->down && c->remote_eof && !c->app_shut) {
        shutdown(c->fd, SHUT_WR);
        c->app_shut = 1;
        maybe_finish(c);
    }
}

static err_t on_recv(void *argument, struct tcp_pcb *pcb, struct pbuf *packet, err_t error) {
    (void)pcb;
    client *c = argument;
    if (!c || c->doomed) {
        if (packet) pbuf_free(packet);
        return ERR_OK;
    }
    if (!packet || error != ERR_OK) {
        if (packet) pbuf_free(packet);
        c->remote_eof = 1;
        in_lwip++;
        push_down(c);
        in_lwip--;
        return ERR_OK;
    }
    if (c->down) {
        pbuf_cat(c->down, packet);
    } else {
        c->down = packet;
        c->down_offset = 0;
    }
    in_lwip++;
    push_down(c);
    in_lwip--;
    return ERR_OK;
}

static err_t on_sent(void *argument, struct tcp_pcb *pcb, u16_t length) {
    (void)pcb;
    client *c = argument;
    if (!c || c->doomed) return ERR_OK;
    mr_vpn_count_out(c->socks->tunnel, length);
    in_lwip++;
    push_up(c);
    maybe_finish(c);
    in_lwip--;
    return ERR_OK;
}

static void on_error(void *argument, err_t error) {
    client *c = argument;
    if (!c) return;
    c->pcb = NULL;  /* lwIP has freed it */
    in_lwip++;
    if (c->state == C_CONNECTING) {
        mr_vpn_log(c->socks->tunnel, "connect to port %u failed: lwIP error %d", c->port, error);
        reply_request(c, socks_code(error));
    } else {
        kill_client(c);
    }
    in_lwip--;
}

static err_t on_connected(void *argument, struct tcp_pcb *pcb, err_t error) {
    (void)pcb;
    client *c = argument;
    if (!c || c->doomed) return ERR_OK;
    in_lwip++;
    if (error != ERR_OK) {
        reply_request(c, socks_code(error));
    } else {
        c->state = C_RELAY;
        c->deadline = MR_VPN_FOREVER;
        atomic_fetch_add(&c->socks->tunnel->connections, 1);
        tcp_nagle_disable(c->pcb);
        reply_request(c, 0);
    }
    in_lwip--;
    return ERR_OK;
}

static void start_connect(client *c, const ip_addr_t *address) {
    mr_vpn_tunnel *tunnel = c->socks->tunnel;
    c->state = C_CONNECTING;
    c->deadline = mr_vpn_now_ms() + CONNECT_TIMEOUT_MS;
    c->pcb = tcp_new_ip_type(IP_GET_TYPE(address));
    if (!c->pcb) {
        reply_request(c, 1);
        return;
    }
    tcp_bind_netif(c->pcb, &tunnel->netif);
    tcp_arg(c->pcb, c);
    tcp_recv(c->pcb, on_recv);
    tcp_sent(c->pcb, on_sent);
    tcp_err(c->pcb, on_error);
    ip_set_option(c->pcb, SOF_KEEPALIVE);
    c->pcb->keep_idle = 60000;
    c->pcb->keep_intvl = 15000;
    c->pcb->keep_cnt = 4;
    err_t error = tcp_connect(c->pcb, address, c->port, on_connected);
    if (error != ERR_OK) {
        mr_vpn_log(tunnel, "connect to port %u failed: lwIP error %d", c->port, error);
        detach_pcb(c);
        reply_request(c, socks_code(error));
    }
}

static void on_resolved(void *context, int ok, const ip_addr_t *address) {
    client *c = context;
    c->query = NULL;
    if (c->state != C_RESOLVING) return;
    if (!ok) {
        reply_request(c, 4);
        return;
    }
    start_connect(c, address);
}

/* ---- the handshake -------------------------------------------------------- */

static int equal_constant_time(const uint8_t *a, size_t a_length, const char *b) {
    size_t b_length = strlen(b);
    uint8_t difference = (uint8_t)(a_length != b_length);
    for (size_t i = 0; i < b_length; i++) difference |= (uint8_t)((i < a_length ? a[i] : 0) ^ (uint8_t)b[i]);
    return difference == 0;
}

static void consume(client *c, size_t length) {
    memmove(c->in, c->in + length, c->in_length - length);
    c->in_length -= length;
}

/* Advances the handshake with what has come; returns when it needs more. */
static void handshake(client *c) {
    for (;;) {
        if (c->state == C_GREETING) {
            if (c->in_length < 2) return;
            size_t needed = 2 + c->in[1];
            if (c->in[0] != 5) {
                kill_client(c);
                return;
            }
            if (c->in_length < needed) return;
            int offers_password = memchr(c->in + 2, 2, c->in[1]) != NULL;
            consume(c, needed);
            if (!offers_password) {
                const uint8_t refuse[2] = {5, 0xff};
                reply(c, refuse, 2, 1);
                return;
            }
            const uint8_t choose[2] = {5, 2};
            reply(c, choose, 2, 0);
            c->state = C_AUTH;
        } else if (c->state == C_AUTH) {
            if (c->in_length < 2) return;
            size_t user_length = c->in[1];
            if (c->in_length < 2 + user_length + 1) return;
            size_t password_length = c->in[2 + user_length];
            size_t needed = 3 + user_length + password_length;
            if (c->in_length < needed) return;
            int ok = c->in[0] == 1 && equal_constant_time(c->in + 2, user_length, c->socks->username) &&
                     equal_constant_time(c->in + 3 + user_length, password_length, c->socks->password);
            mr_vpn_wipe(c->in, needed);
            consume(c, needed);
            const uint8_t answer[2] = {1, ok ? 0 : 1};
            reply(c, answer, 2, !ok);
            if (!ok) return;
            c->state = C_REQUEST;
        } else if (c->state == C_REQUEST) {
            if (c->in_length < 5) return;
            if (c->in[0] != 5) {
                kill_client(c);
                return;
            }
            if (c->in[1] != 1) {
                reply_request(c, 7);  /* command not supported */
                return;
            }
            size_t needed;
            switch (c->in[3]) {
            case 1: needed = 4 + 4 + 2; break;
            case 4: needed = 4 + 16 + 2; break;
            case 3: needed = 4 + 1 + (size_t)c->in[4] + 2; break;
            default:
                reply_request(c, 8);
                return;
            }
            if (c->in_length < needed) return;
            c->port = (uint16_t)((c->in[needed - 2] << 8) | c->in[needed - 1]);
            ip_addr_t address;
            if (c->in[3] == 1) {
                IP_ADDR4(&address, c->in[4], c->in[5], c->in[6], c->in[7]);
                consume(c, needed);
                start_connect(c, &address);
            } else if (c->in[3] == 4) {
                uint32_t words[4];
                memcpy(words, c->in + 4, 16);
                IP_ADDR6(&address, words[0], words[1], words[2], words[3]);
                consume(c, needed);
                start_connect(c, &address);
            } else {
                char name[256];
                memcpy(name, c->in + 5, c->in[4]);
                name[c->in[4]] = 0;
                consume(c, needed);
                if (ipaddr_aton(name, &address)) {
                    start_connect(c, &address);
                } else {
                    c->state = C_RESOLVING;
                    c->deadline = MR_VPN_FOREVER;
                    c->query = mr_vpn_dns_resolve(c->socks->tunnel->dns, name, on_resolved, c);
                }
            }
            return;
        } else {
            return;
        }
        if (c->state == C_DEAD) return;
    }
}

/* ---- the app's side ------------------------------------------------------- */

static void on_client_fd(void *context, int fd, short revents) {
    (void)fd;
    client *c = context;
    if (c->state == C_DEAD) return;
    if (revents & POLLOUT) {
        if (c->reply_length) send_pending_reply(c);
        if (c->state == C_DEAD) return;
        if (c->state == C_RELAY) push_down(c);
        if (c->state == C_DEAD) return;
    }
    if (!(revents & (POLLIN | POLLHUP | POLLERR))) return;
    if (c->state == C_GREETING || c->state == C_AUTH || c->state == C_REQUEST) {
        ssize_t n = recv(c->fd, c->in + c->in_length, sizeof c->in - c->in_length, 0);
        if (n <= 0) {
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
            kill_client(c);
            return;
        }
        c->in_length += (size_t)n;
        handshake(c);
        return;
    }
    if (c->state == C_RELAY && !c->app_eof && c->up_length < UP_CAPACITY) {
        ssize_t n = recv(c->fd, c->up + c->up_length, UP_CAPACITY - c->up_length, 0);
        if (n > 0) {
            c->up_length += (size_t)n;
        } else if (n == 0) {
            c->app_eof = 1;
        } else if (errno != EAGAIN && errno != EINTR) {
            kill_client(c);
            return;
        }
        push_up(c);
        maybe_finish(c);
    } else if (revents & (POLLHUP | POLLERR)) {
        if (c->state != C_RELAY) kill_client(c);
    }
}

static void on_listener(void *context, int fd, short revents) {
    (void)revents;
    mr_vpn_socks *socks = context;
    for (;;) {
        int accepted = accept(fd, NULL, NULL);
        if (accepted < 0) return;
        set_nonblocking(accepted);
        int one = 1;
        setsockopt(accepted, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        client *c = calloc(1, sizeof *c);
        uint8_t *up = malloc(UP_CAPACITY);
        if (!c || !up) {
            free(c);
            free(up);
            close(accepted);
            continue;
        }
        c->socks = socks;
        c->fd = accepted;
        c->up = up;
        c->state = C_GREETING;
        c->deadline = mr_vpn_now_ms() + HANDSHAKE_TIMEOUT_MS;
        c->next = socks->clients;
        socks->clients = c;
    }
}

void mr_vpn_socks_add_fds(mr_vpn_socks *socks, mr_vpn_poll_set *set) {
    reap(socks);
    mr_vpn_poll_add(set, socks->listener, POLLIN, on_listener, socks);
    for (client *c = socks->clients; c; c = c->next) {
        if (c->fd < 0) continue;
        short events = 0;
        if (c->reply_length) events |= POLLOUT;
        switch (c->state) {
        case C_GREETING:
        case C_AUTH:
        case C_REQUEST:
            if (!c->reply_length) events |= POLLIN;
            break;
        case C_RELAY:
            if (!c->app_eof && c->up_length < UP_CAPACITY) events |= POLLIN;
            if (c->down) events |= POLLOUT;
            break;
        case C_CLOSING:
            if (!c->reply_length) kill_client(c);
            break;
        default:
            break;
        }
        if (events) mr_vpn_poll_add(set, c->fd, events, on_client_fd, c);
    }
}

int64_t mr_vpn_socks_next_deadline(mr_vpn_socks *socks) {
    int64_t deadline = MR_VPN_FOREVER;
    for (client *c = socks->clients; c; c = c->next) {
        if (c->state != C_DEAD && c->deadline < deadline) deadline = c->deadline;
    }
    return deadline;
}

void mr_vpn_socks_on_time(mr_vpn_socks *socks, int64_t now) {
    for (client *c = socks->clients; c; c = c->next) {
        if (c->state == C_DEAD || c->deadline > now) continue;
        if (c->state == C_CONNECTING) {
            reply_request(c, 4);
        } else {
            kill_client(c);
        }
    }
    /* lwIP may now take what it could not before. */
    for (client *c = socks->clients; c; c = c->next) {
        if (c->state == C_RELAY && c->up_length) push_up(c);
    }
}
