/* mr_vpn: a VPN client inside the app (OpenVPN, SoftEther), with its own
 * TCP/IP stack (lwIP), that the RDP and SSH bridges reach as a SOCKS5 proxy
 * on the loopback. Nothing outside the app goes through the tunnel.
 *
 * Threads: every tunnel runs on one engine thread, which the first start
 * creates. Callbacks come from that thread, one at a time, and must return
 * quickly (copy what they need and hand it on): a slow callback holds up
 * every tunnel. The functions below may be called from any thread, but
 * never from a callback, except mr_vpn_tunnel_respond_certificate.
 *
 * docs/vpn-design.md */
#ifndef MREMOTE_VPN_BRIDGE_H
#define MREMOTE_VPN_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MR_VPN_ABI_VERSION 1u

typedef enum mr_vpn_status {
    MR_VPN_OK = 0,
    MR_VPN_INVALID_ARGUMENT = 1,
    MR_VPN_OUT_OF_MEMORY = 2,
    MR_VPN_INVALID_STATE = 3,
    MR_VPN_UNSUPPORTED = 4,
} mr_vpn_status;

typedef enum mr_vpn_kind {
    MR_VPN_KIND_OPENVPN = 1,
    MR_VPN_KIND_SOFTETHER = 2,
    /* Only in builds with MR_VPN_TEST_HOOKS: a tunnel whose far end is a
     * second netif in the same stack, with a TCP echo server on
     * 10.99.0.2:7 and the name "echo.test" resolving to it. */
    MR_VPN_KIND_TEST_LOOPBACK = 99,
} mr_vpn_kind;

typedef enum mr_vpn_state {
    MR_VPN_STATE_CONNECTING = 1,
    MR_VPN_STATE_CONNECTED = 2,
    /* Final: the tunnel does nothing more; destroy it. */
    MR_VPN_STATE_CLOSED = 3,
} mr_vpn_state;

typedef enum mr_vpn_failure {
    MR_VPN_FAILURE_NONE = 0,
    /* The settings cannot be used (a malformed or unsupported .ovpn). */
    MR_VPN_FAILURE_CONFIGURATION = 1,
    MR_VPN_FAILURE_RESOLVE = 2,
    MR_VPN_FAILURE_CONNECT = 3,
    /* No answer from the server in time. */
    MR_VPN_FAILURE_TIMEOUT = 4,
    MR_VPN_FAILURE_TLS = 5,
    /* The server's certificate failed verification, or the user said no. */
    MR_VPN_FAILURE_CERTIFICATE = 6,
    MR_VPN_FAILURE_AUTHENTICATION = 7,
    MR_VPN_FAILURE_PROTOCOL = 8,
    /* Connected, then the server stopped answering or closed. */
    MR_VPN_FAILURE_CONNECTION_LOST = 9,
    /* mr_vpn_tunnel_stop. */
    MR_VPN_FAILURE_STOPPED = 10,
    /* The server asks for something this client does not do. */
    MR_VPN_FAILURE_UNSUPPORTED = 11,
} mr_vpn_failure;

typedef struct mr_vpn_config {
    uint32_t abi_version;
    mr_vpn_kind kind;

    /* OpenVPN: the whole .ovpn text, inline <ca>/<cert>/<key>/<tls-auth>/
     * <tls-crypt> included. */
    const char *openvpn_config;
    size_t openvpn_config_length;
    /* An encrypted <key>'s passphrase, or NULL. */
    const char *private_key_password;
    size_t private_key_password_length;

    /* SoftEther: the server and the virtual hub. */
    const char *host;
    uint16_t port;
    const char *hub;

    /* OpenVPN auth-user-pass, SoftEther's user. NULL/0 when not used. */
    const char *username;
    size_t username_length;
    const char *password;
    size_t password_length;

    /* SoftEther: the SHA-256 of the server certificate the user accepted
     * before (32 bytes), or NULL to ask (on_certificate). */
    const uint8_t *trusted_certificate_sha256;
} mr_vpn_config;

/* Valid only during the callback. */
typedef struct mr_vpn_ready {
    /* Where the bridges connect, with SOCKS5 user name/password auth
     * (RFC 1929) against these random credentials. */
    uint16_t socks_port;
    const char *socks_username;
    const char *socks_password;
    /* What the tunnel was given, for display: "10.8.0.6/24", "" when none. */
    const char *address;
    const char *address6;
    /* Comma separated, "" when none. */
    const char *dns_servers;
    /* "AES-256-GCM", "SoftEther (TLS_AES_256_GCM_SHA384)", ... */
    const char *cipher;
} mr_vpn_ready;

typedef struct mr_vpn_statistics {
    uint64_t bytes_in;
    uint64_t bytes_out;
    uint32_t connections;
} mr_vpn_statistics;

typedef struct mr_vpn_callbacks {
    void *context;
    /* Every change. failure and detail ("" when none) only with CLOSED. */
    void (*on_state)(void *context, mr_vpn_state state, mr_vpn_failure failure, const char *detail);
    /* Once, when the tunnel carries traffic (after CONNECTED). */
    void (*on_ready)(void *context, const mr_vpn_ready *ready);
    /* A server certificate to accept or not, answered with
     * mr_vpn_tunnel_respond_certificate (from here or later). The DER is
     * valid only during the callback. Unset: refused. */
    void (*on_certificate)(void *context, uint64_t challenge_id, const uint8_t *der, size_t der_length,
                           const uint8_t sha256[32]);
    /* A line for the diagnostics log; never a secret. Optional. */
    void (*on_log)(void *context, const char *line);
} mr_vpn_callbacks;

typedef struct mr_vpn_tunnel mr_vpn_tunnel;

/* Copies config (secrets included, wiped on every cleanup path) and the
 * callback table. */
mr_vpn_status mr_vpn_tunnel_create(const mr_vpn_config *config, const mr_vpn_callbacks *callbacks,
                                   mr_vpn_tunnel **out_tunnel);
/* Starts connecting, on the engine thread. Once. */
mr_vpn_status mr_vpn_tunnel_start(mr_vpn_tunnel *tunnel);
mr_vpn_status mr_vpn_tunnel_respond_certificate(mr_vpn_tunnel *tunnel, uint64_t challenge_id, int accept);
/* Closes the tunnel and every connection through it; CLOSED (STOPPED)
 * follows unless it had already closed. Idempotent. */
void mr_vpn_tunnel_stop(mr_vpn_tunnel *tunnel);
mr_vpn_status mr_vpn_tunnel_statistics(mr_vpn_tunnel *tunnel, mr_vpn_statistics *out);
/* Stops it if needed and waits until the engine has let go of it; no
 * callback comes after this returns. Never from a callback. */
void mr_vpn_tunnel_destroy(mr_vpn_tunnel *tunnel);

#ifdef __cplusplus
}
#endif

#endif
