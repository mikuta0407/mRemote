#include "lookup.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct mr_vpn_lookup {
    _Atomic int references;
    int pipe[2];
    char host[256];
    char service[8];
    int socket_type;
    int count;
    struct sockaddr_storage addresses[MR_VPN_LOOKUP_MAX];
    socklen_t lengths[MR_VPN_LOOKUP_MAX];
    char error[128];
};

static void release(mr_vpn_lookup *lookup) {
    if (atomic_fetch_sub(&lookup->references, 1) != 1) return;
    close(lookup->pipe[0]);
    close(lookup->pipe[1]);
    free(lookup);
}

static void *run(void *argument) {
    mr_vpn_lookup *lookup = argument;
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = lookup->socket_type, .ai_flags = AI_ADDRCONFIG};
    struct addrinfo *results = NULL;
    int status = getaddrinfo(lookup->host, lookup->service, &hints, &results);
    if (status != 0) {
        snprintf(lookup->error, sizeof lookup->error, "%s", gai_strerror(status));
    } else {
        /* IPv4 first: a VPN server's IPv6 is less often reachable. */
        for (int pass = 0; pass < 2; pass++) {
            for (struct addrinfo *r = results; r && lookup->count < MR_VPN_LOOKUP_MAX; r = r->ai_next) {
                if ((pass == 0) != (r->ai_family == AF_INET)) continue;
                memcpy(&lookup->addresses[lookup->count], r->ai_addr, r->ai_addrlen);
                lookup->lengths[lookup->count] = r->ai_addrlen;
                lookup->count++;
            }
        }
        freeaddrinfo(results);
    }
    uint8_t byte = 1;
    ssize_t ignored = write(lookup->pipe[1], &byte, 1);
    (void)ignored;
    release(lookup);
    return NULL;
}

mr_vpn_lookup *mr_vpn_lookup_start(const char *host, uint16_t port, int socket_type) {
    mr_vpn_lookup *lookup = calloc(1, sizeof *lookup);
    if (!lookup) return NULL;
    if (pipe(lookup->pipe) != 0) {
        free(lookup);
        return NULL;
    }
    for (int i = 0; i < 2; i++) fcntl(lookup->pipe[i], F_SETFD, FD_CLOEXEC);
    snprintf(lookup->host, sizeof lookup->host, "%s", host);
    snprintf(lookup->service, sizeof lookup->service, "%u", port);
    lookup->socket_type = socket_type;
    atomic_store(&lookup->references, 2);
    pthread_t thread;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&thread, &attributes, run, lookup) != 0) {
        pthread_attr_destroy(&attributes);
        close(lookup->pipe[0]);
        close(lookup->pipe[1]);
        free(lookup);
        return NULL;
    }
    pthread_attr_destroy(&attributes);
    return lookup;
}

int mr_vpn_lookup_fd(const mr_vpn_lookup *lookup) { return lookup->pipe[0]; }
int mr_vpn_lookup_count(const mr_vpn_lookup *lookup) { return lookup->count; }
const char *mr_vpn_lookup_error(const mr_vpn_lookup *lookup) { return lookup->error[0] ? lookup->error : "no address"; }

const struct sockaddr_storage *mr_vpn_lookup_address(const mr_vpn_lookup *lookup, int index, socklen_t *length) {
    if (index < 0 || index >= lookup->count) return NULL;
    *length = lookup->lengths[index];
    return &lookup->addresses[index];
}

void mr_vpn_lookup_free(mr_vpn_lookup *lookup) {
    if (lookup) release(lookup);
}
