/* Test hooks only: a tunnel whose far end is a second netif in the same
 * stack (10.99.0.2), running a TCP echo server on port 7, a TCP server on
 * port 9 that sends 4 MiB and closes, and a DNS server that answers any
 * name with 10.99.0.2 except names under "missing.". Packets cross on the
 * next engine turn, never from inside lwIP's output. */
#ifdef MR_VPN_TEST_HOOKS

#include "vpn_internal.h"

#include <stdlib.h>
#include <string.h>

#include "lwip/ip.h"
#include "lwip/tcp.h"
#include "lwip/udp.h"

#define BULK_BYTES (4u * 1024 * 1024)

typedef struct pending {
    struct pending *next;
    int to_peer;
    size_t length;
    uint8_t bytes[];
} pending;

typedef struct echo_connection {
    struct tcp_pcb *pcb;
    size_t bulk_left;
} echo_connection;

typedef struct loopback {
    struct netif peer;
    struct tcp_pcb *echo_listener;
    struct tcp_pcb *bulk_listener;
    struct udp_pcb *dns_server;
    pending *head;
    pending *tail;
} loopback;

static void enqueue(loopback *l, int to_peer, struct pbuf *packet) {
    pending *p = malloc(sizeof *p + packet->tot_len);
    if (!p) return;
    p->next = NULL;
    p->to_peer = to_peer;
    p->length = pbuf_copy_partial(packet, p->bytes, packet->tot_len, 0);
    if (l->tail) {
        l->tail->next = p;
    } else {
        l->head = p;
    }
    l->tail = p;
}

static err_t peer_output(struct netif *netif, struct pbuf *packet, const ip4_addr_t *next_hop) {
    (void)next_hop;
    enqueue(netif->state, 0, packet);
    return ERR_OK;
}

static err_t peer_init(struct netif *netif) {
    netif->name[0] = 'l';
    netif->name[1] = 'p';
    netif->mtu = 1400;
    netif->output = peer_output;
    netif->flags = NETIF_FLAG_LINK_UP;
    return ERR_OK;
}

/* ---- the peer's servers ---------------------------------------------- */

static void bulk_send(echo_connection *e) {
    static uint8_t pattern[8192];
    if (!pattern[1]) {
        for (size_t i = 0; i < sizeof pattern; i++) pattern[i] = (uint8_t)(i * 7 + 3);
    }
    while (e->bulk_left && tcp_sndbuf(e->pcb) > 0 && tcp_sndqueuelen(e->pcb) < TCP_SND_QUEUELEN - 4) {
        size_t offset = (BULK_BYTES - e->bulk_left) % sizeof pattern;
        size_t chunk = sizeof pattern - offset;
        if (chunk > e->bulk_left) chunk = e->bulk_left;
        if (chunk > tcp_sndbuf(e->pcb)) chunk = tcp_sndbuf(e->pcb);
        if (tcp_write(e->pcb, pattern + offset, (u16_t)chunk, TCP_WRITE_FLAG_COPY) != ERR_OK) break;
        e->bulk_left -= chunk;
    }
    tcp_output(e->pcb);
    if (!e->bulk_left) {
        tcp_arg(e->pcb, NULL);
        tcp_sent(e->pcb, NULL);
        tcp_recv(e->pcb, NULL);
        tcp_close(e->pcb);
        free(e);
    }
}

static err_t bulk_sent(void *argument, struct tcp_pcb *pcb, u16_t length) {
    (void)pcb;
    (void)length;
    if (argument) bulk_send(argument);
    return ERR_OK;
}

static err_t echo_recv(void *argument, struct tcp_pcb *pcb, struct pbuf *packet, err_t error) {
    (void)argument;
    (void)error;
    if (!packet) {
        tcp_close(pcb);
        return ERR_OK;
    }
    /* Echo what fits; the rest waits (the window holds it back). */
    for (struct pbuf *q = packet; q; q = q->next) tcp_write(pcb, q->payload, q->len, TCP_WRITE_FLAG_COPY);
    tcp_recved(pcb, packet->tot_len);
    tcp_output(pcb);
    pbuf_free(packet);
    return ERR_OK;
}

static err_t echo_accept(void *argument, struct tcp_pcb *pcb, err_t error) {
    (void)argument;
    if (error != ERR_OK || !pcb) return ERR_VAL;
    tcp_recv(pcb, echo_recv);
    return ERR_OK;
}

static err_t discard_recv(void *argument, struct tcp_pcb *pcb, struct pbuf *packet, err_t error) {
    (void)argument;
    (void)error;
    if (packet) {
        tcp_recved(pcb, packet->tot_len);
        pbuf_free(packet);
    }
    return ERR_OK;
}

static err_t bulk_accept(void *argument, struct tcp_pcb *pcb, err_t error) {
    (void)argument;
    if (error != ERR_OK || !pcb) return ERR_VAL;
    echo_connection *e = calloc(1, sizeof *e);
    if (!e) return ERR_MEM;
    e->pcb = pcb;
    e->bulk_left = BULK_BYTES;
    tcp_arg(pcb, e);
    tcp_sent(pcb, bulk_sent);
    tcp_recv(pcb, discard_recv);
    bulk_send(e);
    return ERR_OK;
}

static void dns_answer(void *argument, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *from, u16_t port) {
    (void)argument;
    uint8_t q[512];
    size_t length = pbuf_copy_partial(p, q, sizeof q, 0);
    pbuf_free(p);
    if (length < 17) return;
    size_t offset = 12;
    char name[256] = "";
    while (offset < length && q[offset]) {
        size_t label = q[offset];
        if (strlen(name) + label + 2 > sizeof name || offset + 1 + label > length) return;
        if (name[0]) strcat(name, ".");
        strncat(name, (char *)q + offset + 1, label);
        offset += 1 + label;
    }
    offset += 1;
    if (offset + 4 > length) return;
    uint16_t type = (uint16_t)(q[offset] << 8 | q[offset + 1]);
    size_t question_end = offset + 4;
    int missing = strncmp(name, "missing.", 8) == 0;
    uint8_t r[600];
    memcpy(r, q, question_end);
    r[2] = 0x81;
    r[3] = missing ? 0x83 : 0x80;
    r[6] = 0;
    r[7] = (!missing && type == 1) ? 1 : 0;
    size_t out = question_end;
    if (!missing && type == 1) {
        const uint8_t answer[] = {0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 10, 99, 0, 2};
        memcpy(r + out, answer, sizeof answer);
        out += sizeof answer;
    }
    struct pbuf *reply = pbuf_alloc(PBUF_TRANSPORT, (u16_t)out, PBUF_RAM);
    if (!reply) return;
    memcpy(reply->payload, r, out);
    udp_sendto(pcb, reply, from, port);
    pbuf_free(reply);
}

/* ---- the protocol ------------------------------------------------------ */

static int loopback_start(mr_vpn_tunnel *tunnel) {
    loopback *l = calloc(1, sizeof *l);
    if (!l) {
        mr_vpn_tunnel_fail(tunnel, MR_VPN_FAILURE_PROTOCOL, "out of memory");
        return -1;
    }
    tunnel->protocol = l;
    ip4_addr_t address, netmask, gateway;
    IP4_ADDR(&netmask, 255, 255, 255, 0);
    IP4_ADDR(&gateway, 10, 99, 0, 2);
    IP4_ADDR(&address, 10, 99, 0, 2);
    netif_add(&l->peer, &address, &netmask, &gateway, l, peer_init, ip_input);
    netif_set_up(&l->peer);

    l->echo_listener = tcp_new();
    tcp_bind_netif(l->echo_listener, &l->peer);
    tcp_bind(l->echo_listener, IP_ADDR_ANY, 7);
    l->echo_listener = tcp_listen(l->echo_listener);
    tcp_accept(l->echo_listener, echo_accept);
    l->bulk_listener = tcp_new();
    tcp_bind_netif(l->bulk_listener, &l->peer);
    tcp_bind(l->bulk_listener, IP_ADDR_ANY, 9);
    l->bulk_listener = tcp_listen(l->bulk_listener);
    tcp_accept(l->bulk_listener, bulk_accept);
    l->dns_server = udp_new();
    udp_bind_netif(l->dns_server, &l->peer);
    udp_bind(l->dns_server, IP_ADDR_ANY, 53);
    udp_recv(l->dns_server, dns_answer, l);

    if (mr_vpn_tunnel_open_l3(tunnel, 1400) != 0) {
        mr_vpn_tunnel_fail(tunnel, MR_VPN_FAILURE_PROTOCOL, "no netif");
        return -1;
    }
    IP4_ADDR(&address, 10, 99, 0, 1);
    mr_vpn_tunnel_set_ipv4(tunnel, &address, &netmask, &gateway);
    ip_addr_t dns;
    IP_ADDR4(&dns, 10, 99, 0, 2);
    mr_vpn_tunnel_add_dns(tunnel, &dns);
    strlcpy(tunnel->cipher, "loopback", sizeof tunnel->cipher);
    mr_vpn_tunnel_connected(tunnel);
    mr_vpn_tunnel_ready(tunnel);
    return 0;
}

static void loopback_add_fds(mr_vpn_tunnel *tunnel, mr_vpn_poll_set *set) {
    (void)tunnel;
    (void)set;
}

static int64_t loopback_next_deadline(mr_vpn_tunnel *tunnel) {
    loopback *l = tunnel->protocol;
    return l && l->head ? mr_vpn_now_ms() : MR_VPN_FOREVER;
}

static void loopback_on_time(mr_vpn_tunnel *tunnel, int64_t now) {
    (void)now;
    loopback *l = tunnel->protocol;
    /* Only what was queued before this turn. */
    pending *batch = l->head;
    l->head = l->tail = NULL;
    while (batch) {
        pending *p = batch;
        batch = p->next;
        if (p->to_peer) {
            struct pbuf *packet = pbuf_alloc(PBUF_RAW, (u16_t)p->length, PBUF_POOL);
            if (packet) {
                pbuf_take(packet, p->bytes, (u16_t)p->length);
                if (l->peer.input(packet, &l->peer) != ERR_OK) pbuf_free(packet);
            }
        } else {
            mr_vpn_tunnel_input(tunnel, p->bytes, p->length);
        }
        free(p);
        if (!tunnel->running) break;
    }
    while (batch) {
        pending *p = batch;
        batch = p->next;
        free(p);
    }
}

static void loopback_output(mr_vpn_tunnel *tunnel, struct pbuf *packet) {
    enqueue(tunnel->protocol, 1, packet);
}

static void loopback_close(mr_vpn_tunnel *tunnel) {
    loopback *l = tunnel->protocol;
    if (!l) return;
    if (l->echo_listener) tcp_close(l->echo_listener);
    if (l->bulk_listener) tcp_close(l->bulk_listener);
    if (l->dns_server) udp_remove(l->dns_server);
    netif_remove(&l->peer);
    while (l->head) {
        pending *p = l->head;
        l->head = p->next;
        free(p);
    }
    free(l);
}

const mr_vpn_protocol_ops mr_vpn_loopback_ops = {
    .name = "loopback",
    .start = loopback_start,
    .add_fds = loopback_add_fds,
    .next_deadline = loopback_next_deadline,
    .on_time = loopback_on_time,
    .output = loopback_output,
    .close = loopback_close,
};

#endif
