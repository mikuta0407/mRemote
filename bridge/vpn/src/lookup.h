/* A host name looked up off the engine thread (getaddrinfo blocks), with a
 * file descriptor that becomes readable when it is done. */
#ifndef MR_VPN_LOOKUP_H
#define MR_VPN_LOOKUP_H

#include <netdb.h>
#include <stdint.h>
#include <sys/socket.h>

#define MR_VPN_LOOKUP_MAX 8

typedef struct mr_vpn_lookup mr_vpn_lookup;

mr_vpn_lookup *mr_vpn_lookup_start(const char *host, uint16_t port, int socket_type);
int mr_vpn_lookup_fd(const mr_vpn_lookup *lookup);
/* After the fd is readable: how many addresses (0 when it failed). */
int mr_vpn_lookup_count(const mr_vpn_lookup *lookup);
const struct sockaddr_storage *mr_vpn_lookup_address(const mr_vpn_lookup *lookup, int index, socklen_t *length);
const char *mr_vpn_lookup_error(const mr_vpn_lookup *lookup);
/* Any time, also while it is still looking. */
void mr_vpn_lookup_free(mr_vpn_lookup *lookup);

#endif
