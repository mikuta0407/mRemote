/* What mr_vpn reads from a .ovpn (docs/vpn-design.md 4.5). */
#ifndef MR_VPN_OPENVPN_CONFIG_H
#define MR_VPN_OPENVPN_CONFIG_H

#include <stddef.h>
#include <stdint.h>

#define OVPN_MAX_REMOTES 8

typedef enum ovpn_proto {
    OVPN_PROTO_UDP = 0,
    OVPN_PROTO_TCP = 1,
} ovpn_proto;

typedef enum ovpn_tls_wrap {
    OVPN_WRAP_NONE = 0,
    OVPN_WRAP_AUTH = 1,
    OVPN_WRAP_CRYPT = 2,
} ovpn_tls_wrap;

/* How data packets mark compression, from comp-lzo / compress (or pushed). */
typedef enum ovpn_compress {
    OVPN_COMPRESS_NONE = 0,   /* no framing byte */
    OVPN_COMPRESS_V1 = 1,     /* one byte: 0xFA uncompressed (comp-lzo, compress lzo/lz4/stub) */
    OVPN_COMPRESS_V2 = 2,     /* compress stub-v2 / lz4-v2: escape byte only */
} ovpn_compress;

typedef struct ovpn_remote {
    char host[256];
    uint16_t port;
    ovpn_proto proto;
} ovpn_remote;

typedef struct ovpn_config {
    ovpn_remote remotes[OVPN_MAX_REMOTES];
    int remote_count;
    uint16_t default_port;
    ovpn_proto default_proto;

    /* PEM text, owned (NUL terminated), or NULL. */
    char *ca;
    char *cert;
    char *key;
    uint8_t static_key[256];  /* tls-auth / tls-crypt key */
    ovpn_tls_wrap wrap;
    int key_direction;        /* -1 none (bidirectional), 0, 1 */

    char cipher[64];          /* "cipher", the fallback before NCP */
    char data_ciphers[256];   /* colon separated */
    char auth[32];            /* data channel / tls-auth digest, default SHA1 */
    int auth_user_pass;
    int remote_cert_tls_server;
    char verify_x509_name[256];
    int verify_x509_type;     /* 0 none, 1 subject, 2 name (CN), 3 name-prefix */
    int tls_version_min_13;
    int reneg_seconds;
    ovpn_compress compress;
    uint16_t tun_mtu;
    uint16_t mssfix;

    /* Directives that were not understood, for the editor; comma separated. */
    char ignored[512];
} ovpn_config;

/* Parses text (length bytes). Returns 0, or -1 with error set to why it
 * cannot be used. Free with ovpn_config_free either way. */
int ovpn_config_parse(const char *text, size_t length, ovpn_config *config, char *error, size_t error_size);
void ovpn_config_free(ovpn_config *config);

/* Reads an "OpenVPN Static key V1" block into 256 bytes. */
int ovpn_parse_static_key(const char *text, uint8_t out[256]);

#endif
