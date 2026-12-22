#ifndef MR_VPN_CRYPTO_UTIL_H
#define MR_VPN_CRYPTO_UTIL_H

#include <stddef.h>
#include <stdint.h>

void mr_vpn_sha256(const uint8_t *bytes, size_t length, uint8_t out[32]);

#endif
