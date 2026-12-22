/* Names inside the VPN, asked of the DNS servers the tunnel was given, over
 * UDP bound to the tunnel's netif. lwIP's own resolver has one set of
 * servers for the whole stack; each tunnel needs its own. A, then AAAA. */
#include "vpn_internal.h"

#include <stdlib.h>
#include <string.h>

#include "lwip/udp.h"

#define TRY_TIMEOUT_MS 2000
#define ROUNDS 2

typedef struct query {
    struct query *next;
    mr_vpn_dns *dns;
    char name[256];
    mr_vpn_dns_done done;
    void *context;
    uint16_t id;
    uint16_t type;   /* 1 = A, 28 = AAAA */
    int attempt;     /* server index + rounds */
    int64_t deadline;
    int finished;
} query;

struct mr_vpn_dns {
    mr_vpn_tunnel *tunnel;
    struct udp_pcb *pcb;
    query *queries;
};

static size_t encode_name(const char *name, uint8_t *out, size_t capacity) {
    size_t length = 0;
    const char *label = name;
    while (*label) {
        const char *dot = strchr(label, '.');
        size_t label_length = dot ? (size_t)(dot - label) : strlen(label);
        if (label_length == 0 || label_length > 63 || length + 1 + label_length + 1 > capacity) return 0;
        out[length++] = (uint8_t)label_length;
        memcpy(out + length, label, label_length);
        length += label_length;
        if (!dot) break;
        label = dot + 1;
    }
    if (length == 0 || length + 1 > capacity) return 0;
    out[length++] = 0;
    return length;
}

static void finish(query *q, int ok, const ip_addr_t *address) {
    if (q->finished) return;
    q->finished = 1;
    q->done(q->context, ok, address);
}

static void send_query(query *q) {
    mr_vpn_dns *dns = q->dns;
    mr_vpn_tunnel *tunnel = dns->tunnel;
    int servers = tunnel->dns_count;
    if (servers == 0 || q->attempt >= servers * ROUNDS) {
        if (q->type == 1) {
            q->type = 28;
            q->attempt = 0;
        } else {
            finish(q, 0, NULL);
            return;
        }
    }
    q->id = (uint16_t)arc4random();
    uint8_t packet[300];
    size_t length = 0;
    packet[length++] = (uint8_t)(q->id >> 8);
    packet[length++] = (uint8_t)q->id;
    packet[length++] = 0x01;  /* RD */
    packet[length++] = 0;
    packet[length++] = 0;
    packet[length++] = 1;     /* QDCOUNT */
    memset(packet + length, 0, 6);
    length += 6;
    size_t name_length = encode_name(q->name, packet + length, sizeof packet - length - 4);
    if (!name_length) {
        finish(q, 0, NULL);
        return;
    }
    length += name_length;
    packet[length++] = (uint8_t)(q->type >> 8);
    packet[length++] = (uint8_t)q->type;
    packet[length++] = 0;
    packet[length++] = 1;     /* IN */
    const ip_addr_t *server = &tunnel->dns_servers[q->attempt % servers];
    q->attempt++;
    q->deadline = mr_vpn_now_ms() + TRY_TIMEOUT_MS;
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)length, PBUF_RAM);
    if (!p) return;
    memcpy(p->payload, packet, length);
    udp_sendto(dns->pcb, p, server, 53);
    pbuf_free(p);
}

static size_t skip_name(const uint8_t *packet, size_t length, size_t offset) {
    while (offset < length) {
        uint8_t label = packet[offset];
        if (label == 0) return offset + 1;
        if ((label & 0xc0) == 0xc0) return offset + 2;
        offset += 1 + label;
    }
    return 0;
}

static void on_answer(void *argument, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *from, u16_t port) {
    (void)pcb;
    (void)from;
    (void)port;
    mr_vpn_dns *dns = argument;
    uint8_t packet[1500];
    size_t length = pbuf_copy_partial(p, packet, sizeof packet, 0);
    pbuf_free(p);
    if (length < 12) return;
    uint16_t id = (uint16_t)(packet[0] << 8 | packet[1]);
    query *q = dns->queries;
    while (q && (q->finished || q->id != id)) q = q->next;
    if (!q) return;
    int rcode = packet[3] & 0x0f;
    uint16_t questions = (uint16_t)(packet[4] << 8 | packet[5]);
    uint16_t answers = (uint16_t)(packet[6] << 8 | packet[7]);
    size_t offset = 12;
    for (uint16_t i = 0; i < questions && offset; i++) {
        offset = skip_name(packet, length, offset);
        if (offset) offset += 4;
    }
    for (uint16_t i = 0; i < answers && offset && offset < length; i++) {
        offset = skip_name(packet, length, offset);
        if (!offset || offset + 10 > length) break;
        uint16_t type = (uint16_t)(packet[offset] << 8 | packet[offset + 1]);
        uint16_t data_length = (uint16_t)(packet[offset + 8] << 8 | packet[offset + 9]);
        offset += 10;
        if (offset + data_length > length) break;
        if (type == 1 && data_length == 4 && q->type == 1) {
            ip_addr_t address;
            IP_ADDR4(&address, packet[offset], packet[offset + 1], packet[offset + 2], packet[offset + 3]);
            finish(q, 1, &address);
            return;
        }
        if (type == 28 && data_length == 16 && q->type == 28) {
            uint32_t words[4];
            memcpy(words, packet + offset, 16);
            ip_addr_t address;
            IP_ADDR6(&address, words[0], words[1], words[2], words[3]);
            finish(q, 1, &address);
            return;
        }
        offset += data_length;
    }
    /* No address of this type: NXDOMAIN ends it; otherwise try AAAA. */
    if (rcode == 3) {
        finish(q, 0, NULL);
    } else if (q->type == 1) {
        q->type = 28;
        q->attempt = 0;
        send_query(q);
    } else {
        finish(q, 0, NULL);
    }
}

mr_vpn_dns *mr_vpn_dns_create(mr_vpn_tunnel *tunnel) {
    mr_vpn_dns *dns = calloc(1, sizeof *dns);
    if (!dns) return NULL;
    dns->tunnel = tunnel;
    dns->pcb = udp_new_ip_type(IPADDR_TYPE_ANY);
    if (!dns->pcb) {
        free(dns);
        return NULL;
    }
    udp_bind_netif(dns->pcb, &tunnel->netif);
    udp_bind(dns->pcb, IP_ANY_TYPE, 0);
    udp_recv(dns->pcb, on_answer, dns);
    return dns;
}

void *mr_vpn_dns_resolve(mr_vpn_dns *dns, const char *name, mr_vpn_dns_done done, void *context) {
    query *q = dns ? calloc(1, sizeof *q) : NULL;
    if (!q) {
        done(context, 0, NULL);
        return NULL;
    }
    q->dns = dns;
    strlcpy(q->name, name, sizeof q->name);
    size_t length = strlen(q->name);
    if (length && q->name[length - 1] == '.') q->name[length - 1] = 0;
    q->done = done;
    q->context = context;
    q->type = 1;
    q->next = dns->queries;
    dns->queries = q;
    send_query(q);
    if (q->finished) return NULL;
    return q;
}

void mr_vpn_dns_cancel(mr_vpn_dns *dns, void *handle) {
    (void)dns;
    query *q = handle;
    if (q) q->finished = 1;
}

int64_t mr_vpn_dns_next_deadline(mr_vpn_dns *dns) {
    int64_t deadline = MR_VPN_FOREVER;
    for (query *q = dns->queries; q; q = q->next) {
        if (!q->finished && q->deadline < deadline) deadline = q->deadline;
    }
    return deadline;
}

void mr_vpn_dns_on_time(mr_vpn_dns *dns, int64_t now) {
    for (query *q = dns->queries; q; q = q->next) {
        if (!q->finished && q->deadline <= now) send_query(q);
    }
    for (query **link = &dns->queries; *link;) {
        query *q = *link;
        if (q->finished) {
            *link = q->next;
            free(q);
        } else {
            link = &q->next;
        }
    }
}

void mr_vpn_dns_close(mr_vpn_dns *dns) {
    if (!dns) return;
    while (dns->queries) {
        query *q = dns->queries;
        dns->queries = q->next;
        free(q);
    }
    if (dns->pcb) udp_remove(dns->pcb);
    free(dns);
}
