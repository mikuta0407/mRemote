/* Small digests on top of OpenSSL, and SHA-0 (SoftEther's password hash),
 * which OpenSSL 3 no longer has. */
#include "crypto_util.h"

#include <string.h>

#include <openssl/evp.h>

void mr_vpn_sha256(const uint8_t *bytes, size_t length, uint8_t out[32]) {
    unsigned int written = 0;
    EVP_Digest(bytes, length, out, &written, EVP_sha256(), NULL);
}
