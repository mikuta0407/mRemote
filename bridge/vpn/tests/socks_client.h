#ifndef MR_VPN_TEST_SOCKS_CLIENT_H
#define MR_VPN_TEST_SOCKS_CLIENT_H

#include <stdint.h>

/* A blocking SOCKS5 CONNECT through 127.0.0.1:port with RFC 1929 auth.
 * Returns the connected socket, or -1 with *reply set to the SOCKS reply
 * code (or -1 when auth or the greeting failed). */
int socks_connect(uint16_t port, const char *username, const char *password, const char *host,
                  uint16_t destination_port, int *reply);

#endif
