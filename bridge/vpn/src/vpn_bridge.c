/* The engine: one thread that owns lwIP and runs every tunnel, and the
 * public functions that hand work to it. */
#include "vpn_internal.h"
#include "crypto_util.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lwip/dhcp.h"
#include "lwip/etharp.h"
#include "lwip/ethip6.h"
#include "lwip/init.h"
#include "lwip/ip4.h"
#include "lwip/ip6.h"
#include "lwip/nd6.h"
#include "lwip/timeouts.h"
#include "netif/ethernet.h"

/* ---- time ------------------------------------------------------------ */

int64_t mr_vpn_now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

/* lwIP's clock. */
u32_t sys_now(void) {
    return (u32_t)mr_vpn_now_ms();
}

void mr_vpn_lwip_assert(const char *message, const char *file, int line) {
    fprintf(stderr, "lwIP assertion \"%s\" failed at %s:%d\n", message, file, line);
    abort();
}

void mr_vpn_wipe(void *bytes, size_t length) {
    if (!bytes) return;
    volatile uint8_t *p = bytes;
    while (length--) *p++ = 0;
}

/* ---- the engine -------------------------------------------------------- */

static pthread_mutex_t engine_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t engine_once = PTHREAD_ONCE_INIT;
static int engine_started;
static int wake_pipe[2] = {-1, -1};
static mr_vpn_tunnel *engine_tunnels;  /* under engine_lock for links */

static void wake_engine(void) {
    if (wake_pipe[1] >= 0) {
        uint8_t byte = 1;
        ssize_t ignored = write(wake_pipe[1], &byte, 1);
        (void)ignored;
    }
}

static void drain_wake(void *context, int fd, short revents) {
    (void)context;
    (void)revents;
    uint8_t buffer[64];
    while (read(fd, buffer, sizeof buffer) > 0) {
    }
}

void mr_vpn_poll_add(mr_vpn_poll_set *set, int fd, short events, mr_vpn_fd_handler handler, void *context) {
    if (fd < 0) return;
    if (set->count == set->capacity) {
        size_t capacity = set->capacity ? set->capacity * 2 : 32;
        struct pollfd *fds = realloc(set->fds, capacity * sizeof *fds);
        if (!fds) return;
        set->fds = fds;
        mr_vpn_fd_handler *handlers = realloc(set->handlers, capacity * sizeof *handlers);
        if (!handlers) return;
        set->handlers = handlers;
        void **contexts = realloc(set->contexts, capacity * sizeof *contexts);
        if (!contexts) return;
        set->contexts = contexts;
        set->capacity = capacity;
    }
    set->fds[set->count] = (struct pollfd){.fd = fd, .events = events};
    set->handlers[set->count] = handler;
    set->contexts[set->count] = context;
    set->count++;
}

static void report_state(mr_vpn_tunnel *tunnel, mr_vpn_state state, mr_vpn_failure failure, const char *detail) {
    if (tunnel->callbacks.on_state) tunnel->callbacks.on_state(tunnel->callbacks.context, state, failure, detail);
}

void mr_vpn_log(mr_vpn_tunnel *tunnel, const char *format, ...) {
    if (!tunnel->callbacks.on_log) return;
    char line[512];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(line, sizeof line, format, arguments);
    va_end(arguments);
    tunnel->callbacks.on_log(tunnel->callbacks.context, line);
}

void mr_vpn_count_in(mr_vpn_tunnel *tunnel, size_t bytes) {
    atomic_fetch_add(&tunnel->bytes_in, bytes);
}

void mr_vpn_count_out(mr_vpn_tunnel *tunnel, size_t bytes) {
    atomic_fetch_add(&tunnel->bytes_out, bytes);
}

/* ---- the tunnel's netif ---------------------------------------------- */

static err_t l3_output4(struct netif *netif, struct pbuf *packet, const ip4_addr_t *next_hop) {
    (void)next_hop;
    mr_vpn_tunnel *tunnel = netif->state;
    if (tunnel->running && tunnel->ops->output) tunnel->ops->output(tunnel, packet);
    return ERR_OK;
}

static err_t l3_output6(struct netif *netif, struct pbuf *packet, const ip6_addr_t *next_hop) {
    (void)next_hop;
    mr_vpn_tunnel *tunnel = netif->state;
    if (tunnel->running && tunnel->ops->output) tunnel->ops->output(tunnel, packet);
    return ERR_OK;
}

static err_t l2_linkoutput(struct netif *netif, struct pbuf *frame) {
    mr_vpn_tunnel *tunnel = netif->state;
    if (tunnel->running && tunnel->ops->output) tunnel->ops->output(tunnel, frame);
    return ERR_OK;
}

static struct {
    uint16_t mtu;
    const uint8_t *mac;
} netif_setup;

static err_t l3_init(struct netif *netif) {
    netif->name[0] = 'v';
    netif->name[1] = 'p';
    netif->mtu = netif_setup.mtu;
    netif->output = l3_output4;
    netif->output_ip6 = l3_output6;
    netif->flags = NETIF_FLAG_LINK_UP;
    return ERR_OK;
}

static err_t l2_init(struct netif *netif) {
    netif->name[0] = 'v';
    netif->name[1] = 'e';
    netif->mtu = netif_setup.mtu;
    netif->hwaddr_len = ETH_HWADDR_LEN;
    memcpy(netif->hwaddr, netif_setup.mac, ETH_HWADDR_LEN);
    netif->output = etharp_output;
    netif->output_ip6 = ethip6_output;
    netif->linkoutput = l2_linkoutput;
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET | NETIF_FLAG_LINK_UP;
    return ERR_OK;
}

int mr_vpn_tunnel_open_l3(mr_vpn_tunnel *tunnel, uint16_t mtu) {
    if (tunnel->has_netif) return 0;
    netif_setup.mtu = mtu;
    if (!netif_add_noaddr(&tunnel->netif, tunnel, l3_init, ip_input)) return -1;
    tunnel->has_netif = 1;
    tunnel->is_l2 = 0;
    return 0;
}

int mr_vpn_tunnel_open_l2(mr_vpn_tunnel *tunnel, uint16_t mtu, const uint8_t mac[6]) {
    if (tunnel->has_netif) return 0;
    netif_setup.mtu = mtu;
    netif_setup.mac = mac;
    if (!netif_add_noaddr(&tunnel->netif, tunnel, l2_init, ethernet_input)) return -1;
    tunnel->has_netif = 1;
    tunnel->is_l2 = 1;
    netif_set_up(&tunnel->netif);
    return 0;
}

void mr_vpn_tunnel_set_ipv4(mr_vpn_tunnel *tunnel, const ip4_addr_t *address, const ip4_addr_t *netmask,
                            const ip4_addr_t *gateway) {
    if (!tunnel->has_netif) return;
    netif_set_addr(&tunnel->netif, address, netmask, gateway);
    netif_set_up(&tunnel->netif);
    char text[IP4ADDR_STRLEN_MAX];
    ip4addr_ntoa_r(address, text, sizeof text);
    int prefix = 0;
    for (uint32_t mask = lwip_ntohl(ip4_addr_get_u32(netmask)); mask & 0x80000000u; mask <<= 1) prefix++;
    snprintf(tunnel->address, sizeof tunnel->address, "%s/%d", text, prefix);
}

void mr_vpn_tunnel_set_ipv6(mr_vpn_tunnel *tunnel, const ip6_addr_t *address, int prefix) {
    if (!tunnel->has_netif) return;
    s8_t index = -1;
    if (netif_add_ip6_address(&tunnel->netif, address, &index) == ERR_OK && index >= 0) {
        netif_ip6_addr_set_state(&tunnel->netif, index, IP6_ADDR_PREFERRED);
    }
    netif_set_up(&tunnel->netif);
    char text[IP6ADDR_STRLEN_MAX];
    ip6addr_ntoa_r(address, text, sizeof text);
    snprintf(tunnel->address6, sizeof tunnel->address6, "%s/%d", text, prefix);
}

void mr_vpn_tunnel_add_dns(mr_vpn_tunnel *tunnel, const ip_addr_t *server) {
    if (tunnel->dns_count >= MR_VPN_MAX_DNS) return;
    for (int i = 0; i < tunnel->dns_count; i++) {
        if (ip_addr_eq(&tunnel->dns_servers[i], server)) return;
    }
    ip_addr_copy(tunnel->dns_servers[tunnel->dns_count], *server);
    tunnel->dns_count++;
}

void mr_vpn_tunnel_input(mr_vpn_tunnel *tunnel, const uint8_t *bytes, size_t length) {
    if (!tunnel->has_netif || length == 0 || length > 0xffff) return;
    struct pbuf *packet = pbuf_alloc(PBUF_RAW, (u16_t)length, PBUF_POOL);
    if (!packet) return;
    if (pbuf_take(packet, bytes, (u16_t)length) != ERR_OK || tunnel->netif.input(packet, &tunnel->netif) != ERR_OK) {
        pbuf_free(packet);
    }
}

void mr_vpn_tunnel_connected(mr_vpn_tunnel *tunnel) {
    report_state(tunnel, MR_VPN_STATE_CONNECTED, MR_VPN_FAILURE_NONE, "");
}

void mr_vpn_tunnel_ready(mr_vpn_tunnel *tunnel) {
    if (tunnel->ready || !tunnel->running) return;
    if (!tunnel->dns) tunnel->dns = mr_vpn_dns_create(tunnel);
    uint16_t port = 0;
    char username[33], password[33];
    tunnel->socks = mr_vpn_socks_open(tunnel, &port, username, password);
    if (!tunnel->socks) {
        mr_vpn_tunnel_fail(tunnel, MR_VPN_FAILURE_PROTOCOL, "could not listen on the loopback");
        return;
    }
    tunnel->ready = 1;
    char dns[3 * (IPADDR_STRLEN_MAX + 1)] = "";
    for (int i = 0; i < tunnel->dns_count; i++) {
        char text[IPADDR_STRLEN_MAX];
        ipaddr_ntoa_r(&tunnel->dns_servers[i], text, sizeof text);
        if (i) strlcat(dns, ",", sizeof dns);
        strlcat(dns, text, sizeof dns);
    }
    mr_vpn_log(tunnel, "ready: %s%s%s dns %s", tunnel->address, tunnel->address6[0] ? " " : "", tunnel->address6,
               dns[0] ? dns : "none");
    if (tunnel->callbacks.on_ready) {
        mr_vpn_ready ready = {
            .socks_port = port,
            .socks_username = username,
            .socks_password = password,
            .address = tunnel->address,
            .address6 = tunnel->address6,
            .dns_servers = dns,
            .cipher = tunnel->cipher,
        };
        tunnel->callbacks.on_ready(tunnel->callbacks.context, &ready);
    }
    mr_vpn_wipe(password, sizeof password);
}

uint64_t mr_vpn_tunnel_ask_certificate(mr_vpn_tunnel *tunnel, const uint8_t *der, size_t length) {
    uint64_t id = ++tunnel->next_challenge_id;
    if (!tunnel->callbacks.on_certificate) {
        /* Nobody to ask: refused, on the next turn. */
        pthread_mutex_lock(&tunnel->lock);
        if (tunnel->answer_count < MR_VPN_MAX_ANSWERS) {
            tunnel->answers[tunnel->answer_count].id = id;
            tunnel->answers[tunnel->answer_count].accept = 0;
            tunnel->answer_count++;
        }
        pthread_mutex_unlock(&tunnel->lock);
        return id;
    }
    uint8_t digest[32];
    mr_vpn_sha256(der, length, digest);
    tunnel->callbacks.on_certificate(tunnel->callbacks.context, id, der, length, digest);
    return id;
}

static void close_tunnel(mr_vpn_tunnel *tunnel) {
    if (tunnel->socks) {
        mr_vpn_socks_close(tunnel->socks);
        tunnel->socks = NULL;
    }
    if (tunnel->dns) {
        mr_vpn_dns_close(tunnel->dns);
        tunnel->dns = NULL;
    }
    if (tunnel->ops && tunnel->ops->close) tunnel->ops->close(tunnel);
    tunnel->protocol = NULL;
    if (tunnel->has_netif) {
        if (tunnel->is_l2) dhcp_cleanup(&tunnel->netif);
        netif_remove(&tunnel->netif);
        tunnel->has_netif = 0;
    }
    tunnel->running = 0;
}

void mr_vpn_tunnel_fail(mr_vpn_tunnel *tunnel, mr_vpn_failure failure, const char *format, ...) {
    if (tunnel->closed) return;
    char detail[256] = "";
    if (format) {
        va_list arguments;
        va_start(arguments, format);
        vsnprintf(detail, sizeof detail, format, arguments);
        va_end(arguments);
    }
    if (failure != MR_VPN_FAILURE_STOPPED) mr_vpn_log(tunnel, "closed: %s", detail);
    /* Freed at the end of the engine's turn, not here: the protocol, SOCKS
     * or lwIP code that failed is still on the stack. */
    tunnel->running = 0;
    tunnel->close_pending = 1;
    tunnel->closed = 1;
    report_state(tunnel, MR_VPN_STATE_CLOSED, failure, detail);
}

static void finish_closing(mr_vpn_tunnel *list) {
    for (mr_vpn_tunnel *tunnel = list; tunnel; tunnel = tunnel->next) {
        if (!tunnel->close_pending) continue;
        tunnel->close_pending = 0;
        close_tunnel(tunnel);
    }
}

/* ---- the engine thread ----------------------------------------------- */

static const mr_vpn_protocol_ops *ops_for(mr_vpn_kind kind) {
    switch (kind) {
    case MR_VPN_KIND_OPENVPN: return &mr_vpn_openvpn_ops;
    case MR_VPN_KIND_SOFTETHER: return &mr_vpn_softether_ops;
#ifdef MR_VPN_TEST_HOOKS
    case MR_VPN_KIND_TEST_LOOPBACK: return &mr_vpn_loopback_ops;
#endif
    default: return NULL;
    }
}

/* Requests from other threads: start, stop, answers, destroy. */
static void take_requests(mr_vpn_tunnel *tunnel) {
    pthread_mutex_lock(&tunnel->lock);
    int start = tunnel->start_requested && !tunnel->running && !tunnel->closed;
    tunnel->start_requested = 0;
    int stop = tunnel->stop_requested;
    size_t count = tunnel->answer_count;
    struct { uint64_t id; int accept; } answers[MR_VPN_MAX_ANSWERS];
    memcpy(answers, tunnel->answers, count * sizeof answers[0]);
    tunnel->answer_count = 0;
    pthread_mutex_unlock(&tunnel->lock);

    if (start) {
        tunnel->ops = ops_for(tunnel->kind);
        tunnel->running = 1;
        report_state(tunnel, MR_VPN_STATE_CONNECTING, MR_VPN_FAILURE_NONE, "");
        if (!tunnel->ops) {
            mr_vpn_tunnel_fail(tunnel, MR_VPN_FAILURE_CONFIGURATION, "unsupported kind");
        } else {
            tunnel->ops->start(tunnel);
        }
    }
    for (size_t i = 0; i < count && tunnel->running; i++) {
        if (tunnel->ops->on_certificate_answer) {
            tunnel->ops->on_certificate_answer(tunnel, answers[i].id, answers[i].accept);
        }
    }
    if (stop && !tunnel->closed) mr_vpn_tunnel_fail(tunnel, MR_VPN_FAILURE_STOPPED, "stopped");
    if (tunnel->close_pending) {
        tunnel->close_pending = 0;
        close_tunnel(tunnel);
    }
}

static void *engine_main(void *argument) {
    (void)argument;
    mr_vpn_poll_set set = {0};
    for (;;) {
        /* Requests, and tunnels being let go. */
        pthread_mutex_lock(&engine_lock);
        mr_vpn_tunnel *list = engine_tunnels;
        pthread_mutex_unlock(&engine_lock);
        for (mr_vpn_tunnel *tunnel = list; tunnel; tunnel = tunnel->next) take_requests(tunnel);

        pthread_mutex_lock(&engine_lock);
        for (mr_vpn_tunnel **link = &engine_tunnels; *link;) {
            mr_vpn_tunnel *tunnel = *link;
            pthread_mutex_lock(&tunnel->lock);
            int release = tunnel->destroy_requested && tunnel->closed && !tunnel->close_pending;
            if (release) {
                *link = tunnel->next;
                tunnel->released = 1;
                pthread_cond_broadcast(&tunnel->changed);
            }
            pthread_mutex_unlock(&tunnel->lock);
            if (!release) link = &(*link)->next;
        }
        list = engine_tunnels;
        pthread_mutex_unlock(&engine_lock);

        /* What to wait for. */
        set.count = 0;
        mr_vpn_poll_add(&set, wake_pipe[0], POLLIN, drain_wake, NULL);
        int64_t now = mr_vpn_now_ms();
        int64_t deadline = now + sys_timeouts_sleeptime();
        for (mr_vpn_tunnel *tunnel = list; tunnel; tunnel = tunnel->next) {
            if (!tunnel->running) continue;
            tunnel->ops->add_fds(tunnel, &set);
            int64_t next = tunnel->ops->next_deadline(tunnel);
            if (next < deadline) deadline = next;
            if (tunnel->socks) {
                mr_vpn_socks_add_fds(tunnel->socks, &set);
                next = mr_vpn_socks_next_deadline(tunnel->socks);
                if (next < deadline) deadline = next;
            }
            if (tunnel->dns) {
                next = mr_vpn_dns_next_deadline(tunnel->dns);
                if (next < deadline) deadline = next;
            }
        }
        int64_t wait = deadline - now;
        if (wait < 0) wait = 0;
        if (wait > 1000) wait = 1000;
        int ready = poll(set.fds, (nfds_t)set.count, (int)wait);
        if (ready > 0) {
            for (size_t i = 0; i < set.count; i++) {
                if (set.fds[i].revents) set.handlers[i](set.contexts[i], set.fds[i].fd, set.fds[i].revents);
            }
        }
        finish_closing(list);

        now = mr_vpn_now_ms();
        for (mr_vpn_tunnel *tunnel = list; tunnel; tunnel = tunnel->next) {
            if (!tunnel->running) continue;
            tunnel->ops->on_time(tunnel, now);
            if (tunnel->running && tunnel->socks) mr_vpn_socks_on_time(tunnel->socks, now);
            if (tunnel->running && tunnel->dns) mr_vpn_dns_on_time(tunnel->dns, now);
        }
        sys_check_timeouts();
        finish_closing(list);
    }
    return NULL;
}

static void engine_init(void) {
    if (pipe(wake_pipe) != 0) return;
    for (int i = 0; i < 2; i++) {
        fcntl(wake_pipe[i], F_SETFL, fcntl(wake_pipe[i], F_GETFL) | O_NONBLOCK);
        fcntl(wake_pipe[i], F_SETFD, FD_CLOEXEC);
    }
    lwip_init();
    pthread_t thread;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&thread, &attributes, engine_main, NULL) == 0) engine_started = 1;
    pthread_attr_destroy(&attributes);
}

/* ---- public functions ------------------------------------------------ */

static char *copy_span(const char *bytes, size_t length, int *failed) {
    if (!bytes || length == 0) return NULL;
    if (memchr(bytes, 0, length)) {
        *failed = 1;
        return NULL;
    }
    char *copy = malloc(length + 1);
    if (!copy) {
        *failed = 1;
        return NULL;
    }
    memcpy(copy, bytes, length);
    copy[length] = 0;
    return copy;
}

static void free_secret(char *text, size_t length) {
    if (!text) return;
    mr_vpn_wipe(text, length);
    free(text);
}

static void free_tunnel(mr_vpn_tunnel *tunnel) {
    free_secret(tunnel->openvpn_config, tunnel->openvpn_config_length);
    free_secret(tunnel->private_key_password, tunnel->private_key_password_length);
    free(tunnel->host);
    free(tunnel->hub);
    free_secret(tunnel->username, tunnel->username_length);
    free_secret(tunnel->password, tunnel->password_length);
    pthread_mutex_destroy(&tunnel->lock);
    pthread_cond_destroy(&tunnel->changed);
    mr_vpn_wipe(tunnel, sizeof *tunnel);
    free(tunnel);
}

mr_vpn_status mr_vpn_tunnel_create(const mr_vpn_config *config, const mr_vpn_callbacks *callbacks,
                                   mr_vpn_tunnel **out_tunnel) {
    if (!config || !callbacks || !out_tunnel || config->abi_version != MR_VPN_ABI_VERSION) {
        return MR_VPN_INVALID_ARGUMENT;
    }
    *out_tunnel = NULL;
    if (!ops_for(config->kind)) return MR_VPN_UNSUPPORTED;
    if (config->kind == MR_VPN_KIND_OPENVPN && (!config->openvpn_config || !config->openvpn_config_length)) {
        return MR_VPN_INVALID_ARGUMENT;
    }
    if (config->kind == MR_VPN_KIND_SOFTETHER && (!config->host || !config->host[0] || !config->hub)) {
        return MR_VPN_INVALID_ARGUMENT;
    }
    mr_vpn_tunnel *tunnel = calloc(1, sizeof *tunnel);
    if (!tunnel) return MR_VPN_OUT_OF_MEMORY;
    pthread_mutex_init(&tunnel->lock, NULL);
    pthread_cond_init(&tunnel->changed, NULL);
    tunnel->kind = config->kind;
    tunnel->callbacks = *callbacks;
    int failed = 0;
    tunnel->openvpn_config = copy_span(config->openvpn_config, config->openvpn_config_length, &failed);
    tunnel->openvpn_config_length = tunnel->openvpn_config ? config->openvpn_config_length : 0;
    tunnel->private_key_password =
        copy_span(config->private_key_password, config->private_key_password_length, &failed);
    tunnel->private_key_password_length = tunnel->private_key_password ? config->private_key_password_length : 0;
    if (config->host) tunnel->host = copy_span(config->host, strlen(config->host), &failed);
    if (config->hub) tunnel->hub = copy_span(config->hub, strlen(config->hub), &failed);
    tunnel->port = config->port;
    tunnel->username = copy_span(config->username, config->username_length, &failed);
    tunnel->username_length = tunnel->username ? config->username_length : 0;
    tunnel->password = copy_span(config->password, config->password_length, &failed);
    tunnel->password_length = tunnel->password ? config->password_length : 0;
    if (config->trusted_certificate_sha256) {
        memcpy(tunnel->trusted_sha256, config->trusted_certificate_sha256, 32);
        tunnel->has_trusted_sha256 = 1;
    }
    if (failed) {
        free_tunnel(tunnel);
        return MR_VPN_INVALID_ARGUMENT;
    }
    *out_tunnel = tunnel;
    return MR_VPN_OK;
}

mr_vpn_status mr_vpn_tunnel_start(mr_vpn_tunnel *tunnel) {
    if (!tunnel) return MR_VPN_INVALID_ARGUMENT;
    pthread_once(&engine_once, engine_init);
    if (!engine_started) return MR_VPN_OUT_OF_MEMORY;
    pthread_mutex_lock(&tunnel->lock);
    if (tunnel->attached || tunnel->destroy_requested) {
        pthread_mutex_unlock(&tunnel->lock);
        return MR_VPN_INVALID_STATE;
    }
    tunnel->attached = 1;
    tunnel->start_requested = 1;
    pthread_mutex_unlock(&tunnel->lock);
    pthread_mutex_lock(&engine_lock);
    tunnel->next = engine_tunnels;
    engine_tunnels = tunnel;
    pthread_mutex_unlock(&engine_lock);
    wake_engine();
    return MR_VPN_OK;
}

mr_vpn_status mr_vpn_tunnel_respond_certificate(mr_vpn_tunnel *tunnel, uint64_t challenge_id, int accept) {
    if (!tunnel) return MR_VPN_INVALID_ARGUMENT;
    pthread_mutex_lock(&tunnel->lock);
    mr_vpn_status status = MR_VPN_OK;
    if (tunnel->answer_count >= MR_VPN_MAX_ANSWERS) {
        status = MR_VPN_INVALID_STATE;
    } else {
        tunnel->answers[tunnel->answer_count].id = challenge_id;
        tunnel->answers[tunnel->answer_count].accept = accept ? 1 : 0;
        tunnel->answer_count++;
    }
    pthread_mutex_unlock(&tunnel->lock);
    wake_engine();
    return status;
}

void mr_vpn_tunnel_stop(mr_vpn_tunnel *tunnel) {
    if (!tunnel) return;
    pthread_mutex_lock(&tunnel->lock);
    tunnel->stop_requested = 1;
    pthread_mutex_unlock(&tunnel->lock);
    wake_engine();
}

mr_vpn_status mr_vpn_tunnel_statistics(mr_vpn_tunnel *tunnel, mr_vpn_statistics *out) {
    if (!tunnel || !out) return MR_VPN_INVALID_ARGUMENT;
    out->bytes_in = atomic_load(&tunnel->bytes_in);
    out->bytes_out = atomic_load(&tunnel->bytes_out);
    out->connections = atomic_load(&tunnel->connections);
    return MR_VPN_OK;
}

void mr_vpn_tunnel_destroy(mr_vpn_tunnel *tunnel) {
    if (!tunnel) return;
    pthread_mutex_lock(&tunnel->lock);
    tunnel->destroy_requested = 1;
    tunnel->stop_requested = 1;
    int attached = tunnel->attached;
    pthread_mutex_unlock(&tunnel->lock);
    if (attached) {
        wake_engine();
        pthread_mutex_lock(&tunnel->lock);
        while (!tunnel->released) pthread_cond_wait(&tunnel->changed, &tunnel->lock);
        pthread_mutex_unlock(&tunnel->lock);
    }
    free_tunnel(tunnel);
}
