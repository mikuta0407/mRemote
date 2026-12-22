/* What the parts of mr_vpn share. Everything here runs on the engine thread
 * unless it says otherwise. */
#ifndef MR_VPN_INTERNAL_H
#define MR_VPN_INTERNAL_H

#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>

#include "lwip/ip_addr.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"

#include "mremote/vpn_bridge.h"

#define MR_VPN_FOREVER INT64_MAX

int64_t mr_vpn_now_ms(void);

/* ---- poll set -------------------------------------------------------- */

typedef void (*mr_vpn_fd_handler)(void *context, int fd, short revents);

typedef struct mr_vpn_poll_set {
    struct pollfd *fds;
    mr_vpn_fd_handler *handlers;
    void **contexts;
    size_t count;
    size_t capacity;
} mr_vpn_poll_set;

/* Watch fd for events this turn; handler is called with what came. */
void mr_vpn_poll_add(mr_vpn_poll_set *set, int fd, short events, mr_vpn_fd_handler handler, void *context);

/* ---- a protocol (OpenVPN, SoftEther, the test loopback) -------------- */

typedef struct mr_vpn_protocol_ops {
    const char *name;
    /* Parse the config and begin connecting. Nonzero: failed (the protocol
     * has called mr_vpn_tunnel_fail). */
    int (*start)(mr_vpn_tunnel *tunnel);
    void (*add_fds)(mr_vpn_tunnel *tunnel, mr_vpn_poll_set *set);
    int64_t (*next_deadline)(mr_vpn_tunnel *tunnel);
    void (*on_time)(mr_vpn_tunnel *tunnel, int64_t now);
    /* A packet (L3) or frame (L2) the stack sends into the tunnel. */
    void (*output)(mr_vpn_tunnel *tunnel, struct pbuf *packet);
    void (*on_certificate_answer)(mr_vpn_tunnel *tunnel, uint64_t challenge_id, int accept);
    /* Close sockets and free the protocol's state. */
    void (*close)(mr_vpn_tunnel *tunnel);
} mr_vpn_protocol_ops;

typedef struct mr_vpn_socks mr_vpn_socks;
typedef struct mr_vpn_dns mr_vpn_dns;

#define MR_VPN_MAX_DNS 3
#define MR_VPN_MAX_ANSWERS 8

struct mr_vpn_tunnel {
    /* Fixed after create. */
    mr_vpn_kind kind;
    mr_vpn_callbacks callbacks;
    char *openvpn_config;
    size_t openvpn_config_length;
    char *private_key_password;
    size_t private_key_password_length;
    char *host;
    uint16_t port;
    char *hub;
    char *username;
    size_t username_length;
    char *password;
    size_t password_length;
    uint8_t trusted_sha256[32];
    int has_trusted_sha256;

    /* Shared with other threads, under lock. */
    pthread_mutex_t lock;
    pthread_cond_t changed;
    int start_requested;
    int stop_requested;
    int destroy_requested;
    int attached;     /* in the engine's list */
    int released;     /* the engine let go; destroy may free */
    struct { uint64_t id; int accept; } answers[MR_VPN_MAX_ANSWERS];
    size_t answer_count;
    _Atomic uint64_t bytes_in;
    _Atomic uint64_t bytes_out;
    _Atomic uint32_t connections;

    /* Engine thread only. */
    mr_vpn_tunnel *next;
    int running;        /* started, not closed */
    int closed;         /* CLOSED was reported */
    int close_pending;  /* resources to free at the end of the turn */
    const mr_vpn_protocol_ops *ops;
    void *protocol;
    struct netif netif;
    int has_netif;
    int is_l2;
    int ready;
    mr_vpn_socks *socks;
    mr_vpn_dns *dns;
    ip_addr_t dns_servers[MR_VPN_MAX_DNS];
    int dns_count;
    char address[64];
    char address6[64];
    char cipher[96];
    uint64_t next_challenge_id;
};

/* ---- what protocols call --------------------------------------------- */

void mr_vpn_log(mr_vpn_tunnel *tunnel, const char *format, ...) __attribute__((format(printf, 2, 3)));
/* Reports CONNECTED (once). */
void mr_vpn_tunnel_connected(mr_vpn_tunnel *tunnel);
/* A layer-3 tunnel's netif, with the address the server gave. */
int mr_vpn_tunnel_open_l3(mr_vpn_tunnel *tunnel, uint16_t mtu);
/* A layer-2 tunnel's netif (Ethernet frames), which takes DHCP. */
int mr_vpn_tunnel_open_l2(mr_vpn_tunnel *tunnel, uint16_t mtu, const uint8_t mac[6]);
void mr_vpn_tunnel_set_ipv4(mr_vpn_tunnel *tunnel, const ip4_addr_t *address, const ip4_addr_t *netmask,
                            const ip4_addr_t *gateway);
void mr_vpn_tunnel_set_ipv6(mr_vpn_tunnel *tunnel, const ip6_addr_t *address, int prefix);
void mr_vpn_tunnel_add_dns(mr_vpn_tunnel *tunnel, const ip_addr_t *server);
/* The addresses are set: open the SOCKS5 listener and report on_ready. */
void mr_vpn_tunnel_ready(mr_vpn_tunnel *tunnel);
/* A packet or frame out of the tunnel, into the stack (copied). */
void mr_vpn_tunnel_input(mr_vpn_tunnel *tunnel, const uint8_t *bytes, size_t length);
/* Ask the user; the answer comes to ops->on_certificate_answer. */
uint64_t mr_vpn_tunnel_ask_certificate(mr_vpn_tunnel *tunnel, const uint8_t *der, size_t length);
/* Ends the tunnel: everything through it closes, CLOSED is reported. */
void mr_vpn_tunnel_fail(mr_vpn_tunnel *tunnel, mr_vpn_failure failure, const char *format, ...)
    __attribute__((format(printf, 3, 4)));
void mr_vpn_count_in(mr_vpn_tunnel *tunnel, size_t bytes);
void mr_vpn_count_out(mr_vpn_tunnel *tunnel, size_t bytes);

void mr_vpn_wipe(void *bytes, size_t length);

/* ---- SOCKS5 (socks.c) ------------------------------------------------ */

mr_vpn_socks *mr_vpn_socks_open(mr_vpn_tunnel *tunnel, uint16_t *out_port, char username[33], char password[33]);
void mr_vpn_socks_add_fds(mr_vpn_socks *socks, mr_vpn_poll_set *set);
int64_t mr_vpn_socks_next_deadline(mr_vpn_socks *socks);
void mr_vpn_socks_on_time(mr_vpn_socks *socks, int64_t now);
void mr_vpn_socks_close(mr_vpn_socks *socks);

/* ---- DNS (dns.c) ----------------------------------------------------- */

typedef void (*mr_vpn_dns_done)(void *context, int ok, const ip_addr_t *address);
mr_vpn_dns *mr_vpn_dns_create(mr_vpn_tunnel *tunnel);
/* Resolves name through the tunnel's DNS servers; done is called once
 * (possibly before this returns). Returns a handle to cancel with. */
void *mr_vpn_dns_resolve(mr_vpn_dns *dns, const char *name, mr_vpn_dns_done done, void *context);
void mr_vpn_dns_cancel(mr_vpn_dns *dns, void *query);
int64_t mr_vpn_dns_next_deadline(mr_vpn_dns *dns);
void mr_vpn_dns_on_time(mr_vpn_dns *dns, int64_t now);
void mr_vpn_dns_close(mr_vpn_dns *dns);

/* ---- protocols ------------------------------------------------------- */

extern const mr_vpn_protocol_ops mr_vpn_openvpn_ops;
extern const mr_vpn_protocol_ops mr_vpn_softether_ops;
#ifdef MR_VPN_TEST_HOOKS
extern const mr_vpn_protocol_ops mr_vpn_loopback_ops;
#endif

#endif
