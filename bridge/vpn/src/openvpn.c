/* The OpenVPN client (docs/vpn-design.md 4): the outer transport, the
 * control channel (reliability layer, TLS, key method 2, push), the data
 * channel, keepalive and renegotiation. */
#include "vpn_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include "lookup.h"
#include "openvpn_config.h"
#include "openvpn_crypto.h"

#define OP_SOFT_RESET 3
#define OP_CONTROL 4
#define OP_ACK 5
#define OP_DATA_V1 6
#define OP_HARD_RESET_CLIENT 7
#define OP_HARD_RESET_SERVER 8
#define OP_DATA_V2 9

#define WINDOW 4
#define IN_WINDOW 8
#define MAX_ACKS 8
#define CONTROL_PAYLOAD 1100
#define PACKET_MAX 2048
#define HAND_WINDOW_MS 60000
#define FIRST_ANSWER_MS 12000
#define LAME_DUCK_MS 60000

static const uint8_t ping_magic[16] = {0x2a, 0x18, 0x7b, 0xf3, 0x64, 0x1e, 0xb4, 0xcb,
                                       0x07, 0xed, 0x2d, 0x0a, 0x98, 0x1f, 0xc7, 0x48};
static const uint8_t occ_magic[16] = {0x28, 0x7f, 0x34, 0x6b, 0xd4, 0xef, 0x7a, 0x81,
                                      0x2d, 0x56, 0xb8, 0xd3, 0xaf, 0xc5, 0x45, 0x9c};

typedef struct out_message {
    int used;
    uint32_t id;
    uint8_t opcode;
    size_t length;
    uint8_t payload[CONTROL_PAYLOAD];
    int64_t next_send;
    int64_t interval;
} out_message;

typedef struct in_message {
    int used;
    uint32_t id;
    uint8_t opcode;
    size_t length;
    uint8_t payload[CONTROL_PAYLOAD + 256];
} in_message;

typedef enum key_phase {
    KEY_UNUSED = 0,
    KEY_TLS,        /* reset sent, TLS under way */
    KEY_SENT,       /* our key method 2 message is out */
    KEY_DONE,       /* both key messages exchanged */
} key_phase;

typedef struct key_state {
    key_phase phase;
    uint8_t key_id;
    int initial_sent;
    SSL *ssl;
    BIO *network_in;   /* from the server, into TLS */
    BIO *network_out;  /* from TLS, to the server */
    uint32_t next_out_id;
    uint32_t next_in_id;
    out_message out[WINDOW];
    in_message in[IN_WINDOW];
    uint32_t acks[MAX_ACKS];
    int ack_count;
    uint8_t pre_master[48];
    uint8_t random1[32];
    uint8_t random2[32];
    uint8_t server_random1[32];
    uint8_t server_random2[32];
    uint8_t text[16384];   /* TLS plaintext from the server */
    size_t text_length;
    int server_key_received;
    ovpn_data_key data;
    int64_t started;
    int64_t retire_at;     /* lame duck: decrypt only until then */
} key_state;

typedef enum phase {
    PHASE_RESOLVING,
    PHASE_TCP_CONNECTING,
    PHASE_HANDSHAKE,
    PHASE_CONNECTED,
} phase;

typedef struct ovpn {
    mr_vpn_tunnel *tunnel;
    ovpn_config config;
    ovpn_wrap wrap;
    SSL_CTX *ssl_context;
    phase phase;
    int remote_index;
    mr_vpn_lookup *lookup;
    int address_index;
    int fd;
    ovpn_proto proto;
    int64_t attempt_deadline;
    int64_t hand_deadline;
    int answered;           /* the server has answered on this address */
    uint8_t *tcp_in;
    size_t tcp_in_length;
    uint8_t *tcp_out;
    size_t tcp_out_length;
    uint8_t session_id[8];
    uint8_t remote_session_id[8];
    int have_remote_session;
    key_state keys[2];
    int primary;            /* index into keys */
    uint8_t next_key_id;
    int pushed;
    int64_t next_push_request;
    char push_text[8192];
    size_t push_length;
    char cipher[64];
    int peer_id;
    int ekm;
    ovpn_compress compress;
    char auth_token[512];
    int ping_interval;
    int ping_restart;
    int64_t last_received;
    int64_t last_sent;
    int64_t reneg_at;
    int failed_tls_verify;
    char tls_failure[160];
} ovpn;

static void key_free(key_state *ks);

/* ---- small helpers ---------------------------------------------------- */

static void put32(uint8_t *p, uint32_t value) {
    p[0] = (uint8_t)(value >> 24);
    p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8);
    p[3] = (uint8_t)value;
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void fail(ovpn *o, mr_vpn_failure failure, const char *format, ...) __attribute__((format(printf, 3, 4)));
static void fail(ovpn *o, mr_vpn_failure failure, const char *format, ...) {
    char detail[256];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(detail, sizeof detail, format, arguments);
    va_end(arguments);
    mr_vpn_tunnel_fail(o->tunnel, failure, "%s", detail);
}

static const char *ssl_error_text(void) {
    static char text[160];
    unsigned long code = ERR_get_error();
    if (!code) return "TLS failed";
    ERR_error_string_n(code, text, sizeof text);
    ERR_clear_error();
    return text;
}

/* ---- the outer transport ------------------------------------------------- */

static void send_wire(ovpn *o, const uint8_t *bytes, size_t length) {
    if (o->fd < 0) return;
    o->last_sent = mr_vpn_now_ms();
    if (o->proto == OVPN_PROTO_UDP) {
        send(o->fd, bytes, length, 0);
        return;
    }
    /* TCP: a 2-byte length in front of each packet. */
    if (o->tcp_out_length + length + 2 > 1024 * 1024) return;  /* the socket is stuck: drop */
    uint8_t *buffer = realloc(o->tcp_out, o->tcp_out_length + length + 2);
    if (!buffer) return;
    o->tcp_out = buffer;
    buffer[o->tcp_out_length] = (uint8_t)(length >> 8);
    buffer[o->tcp_out_length + 1] = (uint8_t)length;
    memcpy(buffer + o->tcp_out_length + 2, bytes, length);
    o->tcp_out_length += length + 2;
    ssize_t n = send(o->fd, o->tcp_out, o->tcp_out_length, 0);
    if (n > 0) {
        memmove(o->tcp_out, o->tcp_out + n, o->tcp_out_length - (size_t)n);
        o->tcp_out_length -= (size_t)n;
    }
}

/* ---- control packets ------------------------------------------------------- */

/* [op|key][session][acks][remote session][message id][payload], wrapped. */
static void send_control(ovpn *o, key_state *ks, uint8_t opcode, const out_message *message) {
    uint8_t plain[PACKET_MAX];
    size_t n = 0;
    plain[n++] = (uint8_t)(opcode << 3 | ks->key_id);
    memcpy(plain + n, o->session_id, 8);
    n += 8;
    int acks = ks->ack_count;
    if (acks > MAX_ACKS) acks = MAX_ACKS;
    plain[n++] = (uint8_t)acks;
    for (int i = 0; i < acks; i++) {
        put32(plain + n, ks->acks[i]);
        n += 4;
    }
    if (acks) {
        memcpy(plain + n, o->remote_session_id, 8);
        n += 8;
        memmove(ks->acks, ks->acks + acks, (size_t)(ks->ack_count - acks) * sizeof ks->acks[0]);
        ks->ack_count -= acks;
    }
    if (message) {
        put32(plain + n, message->id);
        n += 4;
        memcpy(plain + n, message->payload, message->length);
        n += message->length;
    }
    uint8_t wire[PACKET_MAX + 64];
    size_t length = ovpn_wrap_packet(&o->wrap, plain, n, wire, sizeof wire);
    if (length) send_wire(o, wire, length);
}

static int out_free_slots(key_state *ks) {
    int free_slots = 0;
    for (int i = 0; i < WINDOW; i++) free_slots += !ks->out[i].used;
    return free_slots;
}

static void queue_message(ovpn *o, key_state *ks, uint8_t opcode, const uint8_t *payload, size_t length) {
    for (int i = 0; i < WINDOW; i++) {
        out_message *m = &ks->out[i];
        if (m->used) continue;
        m->used = 1;
        m->id = ks->next_out_id++;
        m->opcode = opcode;
        m->length = length;
        if (length) memcpy(m->payload, payload, length);
        m->interval = o->proto == OVPN_PROTO_UDP ? 1000 : 10000;
        m->next_send = mr_vpn_now_ms() + m->interval;
        send_control(o, ks, opcode, m);
        return;
    }
}

/* What TLS wants to send, as control messages while the window has room. */
static void flush_tls(ovpn *o, key_state *ks) {
    if (!ks->ssl) return;
    while (out_free_slots(ks) > 0 && BIO_ctrl_pending(ks->network_out) > 0) {
        uint8_t chunk[CONTROL_PAYLOAD];
        int n = BIO_read(ks->network_out, chunk, sizeof chunk);
        if (n <= 0) break;
        queue_message(o, ks, OP_CONTROL, chunk, (size_t)n);
    }
}

static void send_pending_acks(ovpn *o) {
    for (int i = 0; i < 2; i++) {
        key_state *ks = &o->keys[i];
        while (ks->phase != KEY_UNUSED && ks->ack_count > 0) send_control(o, ks, OP_ACK, NULL);
    }
}

/* ---- TLS ------------------------------------------------------------------- */

static int password_callback(char *buffer, int size, int rwflag, void *user) {
    (void)rwflag;
    mr_vpn_tunnel *tunnel = user;
    if (!tunnel->private_key_password) return 0;
    int length = (int)tunnel->private_key_password_length;
    if (length > size) length = size;
    memcpy(buffer, tunnel->private_key_password, (size_t)length);
    return length;
}

static int setup_tls(ovpn *o) {
    o->ssl_context = SSL_CTX_new(TLS_client_method());
    if (!o->ssl_context) return -1;
    SSL_CTX_set_min_proto_version(o->ssl_context, o->config.tls_version_min_13 ? TLS1_3_VERSION : TLS1_2_VERSION);
    SSL_CTX_set_verify(o->ssl_context, SSL_VERIFY_PEER, NULL);
    X509_STORE *store = SSL_CTX_get_cert_store(o->ssl_context);
    BIO *bio = BIO_new_mem_buf(o->config.ca, -1);
    int loaded = 0;
    X509 *certificate;
    while (bio && (certificate = PEM_read_bio_X509(bio, NULL, NULL, NULL))) {
        if (X509_STORE_add_cert(store, certificate) == 1) loaded++;
        X509_free(certificate);
    }
    BIO_free(bio);
    ERR_clear_error();
    if (!loaded) {
        fail(o, MR_VPN_FAILURE_CONFIGURATION, "the <ca> certificate cannot be read");
        return -1;
    }
    if (o->config.cert) {
        bio = BIO_new_mem_buf(o->config.cert, -1);
        certificate = bio ? PEM_read_bio_X509(bio, NULL, NULL, NULL) : NULL;
        int ok = certificate && SSL_CTX_use_certificate(o->ssl_context, certificate) == 1;
        /* Any further certificates in <cert> are the chain. */
        X509 *extra;
        while (ok && (extra = PEM_read_bio_X509(bio, NULL, NULL, NULL))) SSL_CTX_add0_chain_cert(o->ssl_context, extra);
        X509_free(certificate);
        BIO_free(bio);
        ERR_clear_error();
        if (!ok) {
            fail(o, MR_VPN_FAILURE_CONFIGURATION, "the <cert> certificate cannot be read");
            return -1;
        }
        bio = BIO_new_mem_buf(o->config.key, -1);
        EVP_PKEY *key = bio ? PEM_read_bio_PrivateKey(bio, NULL, password_callback, o->tunnel) : NULL;
        BIO_free(bio);
        ok = key && SSL_CTX_use_PrivateKey(o->ssl_context, key) == 1 && SSL_CTX_check_private_key(o->ssl_context) == 1;
        EVP_PKEY_free(key);
        ERR_clear_error();
        if (!ok) {
            fail(o, MR_VPN_FAILURE_CONFIGURATION,
                 o->tunnel->private_key_password ? "the <key> cannot be read (wrong passphrase?)"
                                                 : "the <key> cannot be read (it may need a passphrase)");
            return -1;
        }
    }
    return 0;
}

/* remote-cert-tls server and verify-x509-name, on the server's leaf. */
static int check_server_certificate(ovpn *o, SSL *ssl) {
    X509 *leaf = SSL_get1_peer_certificate(ssl);
    if (!leaf) return -1;
    int ok = 1;
    if (o->config.remote_cert_tls_server) {
        uint32_t usage = X509_get_extended_key_usage(leaf);
        uint32_t key_usage = X509_get_key_usage(leaf);
        if (!(usage & XKU_SSL_SERVER) || (key_usage != UINT32_MAX && !(key_usage & (KU_DIGITAL_SIGNATURE | KU_KEY_ENCIPHERMENT | KU_KEY_AGREEMENT)))) {
            snprintf(o->tls_failure, sizeof o->tls_failure, "the server certificate is not for a server (remote-cert-tls server)");
            ok = 0;
        }
    }
    if (ok && o->config.verify_x509_type) {
        char text[512] = "";
        if (o->config.verify_x509_type == 1) {
            X509_NAME_oneline(X509_get_subject_name(leaf), text, sizeof text);
            /* OpenVPN writes the subject as "C=..., CN=..."; compare loosely. */
            ok = strstr(text, o->config.verify_x509_name) != NULL;
        } else {
            const X509_NAME *subject = X509_get_subject_name(leaf);
            int index = X509_NAME_get_index_by_NID(subject, NID_commonName, -1);
            const X509_NAME_ENTRY *entry = index >= 0 ? X509_NAME_get_entry(subject, index) : NULL;
            unsigned char *utf8 = NULL;
            int utf8_length = entry ? ASN1_STRING_to_UTF8(&utf8, X509_NAME_ENTRY_get_data(entry)) : -1;
            if (utf8_length > 0 && (size_t)utf8_length < sizeof text) memcpy(text, utf8, (size_t)utf8_length + 1);
            OPENSSL_free(utf8);
            ok = o->config.verify_x509_type == 2 ? strcmp(text, o->config.verify_x509_name) == 0
                                                 : strncmp(text, o->config.verify_x509_name, strlen(o->config.verify_x509_name)) == 0;
        }
        if (!ok) snprintf(o->tls_failure, sizeof o->tls_failure, "the server's name is not %s (verify-x509-name)", o->config.verify_x509_name);
    }
    X509_free(leaf);
    return ok ? 0 : -1;
}

static int write_string(uint8_t *out, size_t *n, size_t capacity, const char *text, size_t length) {
    if (*n + 2 + length + 1 > capacity) return -1;
    if (!text) {
        out[(*n)++] = 0;
        out[(*n)++] = 0;
        return 0;
    }
    out[(*n)++] = (uint8_t)((length + 1) >> 8);
    out[(*n)++] = (uint8_t)(length + 1);
    memcpy(out + *n, text, length);
    *n += length;
    out[(*n)++] = 0;
    return 0;
}

/* Key method 2, the client's message. */
static int send_key_method(ovpn *o, key_state *ks) {
    if (RAND_bytes(ks->pre_master, 48) != 1 || RAND_bytes(ks->random1, 32) != 1 || RAND_bytes(ks->random2, 32) != 1) {
        return -1;
    }
    uint8_t message[4096];
    size_t n = 0;
    memset(message, 0, 4);
    n = 4;
    message[n++] = 2;
    memcpy(message + n, ks->pre_master, 48);
    n += 48;
    memcpy(message + n, ks->random1, 32);
    n += 32;
    memcpy(message + n, ks->random2, 32);
    n += 32;
    char options[256];
    snprintf(options, sizeof options, "V4,dev-type tun,link-mtu 1549,tun-mtu %u,proto %s,cipher %s,auth %s,keysize 256,key-method 2,tls-client",
             o->config.tun_mtu, o->proto == OVPN_PROTO_UDP ? "UDPv4" : "TCPv4_CLIENT",
             o->config.cipher[0] ? o->config.cipher : "AES-256-CBC", o->config.auth);
    if (write_string(message, &n, sizeof message, options, strlen(options)) != 0) return -1;
    mr_vpn_tunnel *tunnel = o->tunnel;
    if (o->config.auth_user_pass) {
        const char *password = o->auth_token[0] ? o->auth_token : tunnel->password;
        size_t password_length = o->auth_token[0] ? strlen(o->auth_token) : tunnel->password_length;
        if (write_string(message, &n, sizeof message, tunnel->username ? tunnel->username : "", tunnel->username_length) != 0 ||
            write_string(message, &n, sizeof message, password ? password : "", password ? password_length : 0) != 0) {
            mr_vpn_wipe(message, sizeof message);
            return -1;
        }
    } else {
        write_string(message, &n, sizeof message, NULL, 0);
        write_string(message, &n, sizeof message, NULL, 0);
    }
    char ciphers[300];
    snprintf(ciphers, sizeof ciphers, "%s", o->config.data_ciphers[0] ? o->config.data_ciphers
                                                                        : "AES-256-GCM:AES-128-GCM:CHACHA20-POLY1305");
    if (o->config.cipher[0] && !strcasestr(ciphers, o->config.cipher) && ovpn_cipher_supported(o->config.cipher)) {
        strlcat(ciphers, ":", sizeof ciphers);
        strlcat(ciphers, o->config.cipher, sizeof ciphers);
    }
    char peer_info[600];
    /* IV_PROTO: 2 DATA_V2, 4 REQUEST_PUSH, 8 TLS_KEY_EXPORT. */
    snprintf(peer_info, sizeof peer_info,
             "IV_VER=2.6.12\nIV_PLAT=ios\nIV_PROTO=14\nIV_NCP=2\nIV_CIPHERS=%s\nIV_TCPNL=1\nIV_GUI_VER=mRemote\n", ciphers);
    if (write_string(message, &n, sizeof message, peer_info, strlen(peer_info)) != 0) return -1;
    int written = SSL_write(ks->ssl, message, (int)n);
    mr_vpn_wipe(message, sizeof message);
    if (written != (int)n) return -1;
    ks->phase = KEY_SENT;
    return 0;
}

static int send_control_text(ovpn *o, key_state *ks, const char *text) {
    size_t length = strlen(text) + 1;
    int written = SSL_write(ks->ssl, text, (int)length);
    flush_tls(o, ks);
    return written == (int)length ? 0 : -1;
}

static void handle_push_reply(ovpn *o, char *options);

static int derive_data_key(ovpn *o, key_state *ks) {
    uint8_t key2[256];
    if (o->ekm) {
        static const char label[] = "EXPORTER-OpenVPN-datakeys";
        if (SSL_export_keying_material(ks->ssl, key2, sizeof key2, label, sizeof label - 1, NULL, 0, 0) != 1) return -1;
    } else {
        uint8_t master[48], seed[128];
        memcpy(seed, ks->random1, 32);
        memcpy(seed + 32, ks->server_random1, 32);
        if (ovpn_prf(ks->pre_master, 48, "OpenVPN master secret", seed, 64, master, sizeof master) != 0) return -1;
        memcpy(seed, ks->random2, 32);
        memcpy(seed + 32, ks->server_random2, 32);
        memcpy(seed + 64, o->session_id, 8);
        memcpy(seed + 72, o->remote_session_id, 8);
        int status = ovpn_prf(master, sizeof master, "OpenVPN key expansion", seed, 80, key2, sizeof key2);
        mr_vpn_wipe(master, sizeof master);
        if (status != 0) return -1;
    }
    if (ks->data.ready) ovpn_data_key_free(&ks->data);
    int status = ovpn_data_key_init(&ks->data, o->cipher, o->config.auth, key2);
    mr_vpn_wipe(key2, sizeof key2);
    return status;
}

/* Text messages on the control channel, after the key exchange. */
static void handle_control_text(ovpn *o, key_state *ks, char *text) {
    if (!strncmp(text, "PUSH_REPLY", 10)) {
        if (ks != &o->keys[o->primary] || o->pushed) return;
        handle_push_reply(o, text + 10);
    } else if (!strncmp(text, "AUTH_FAILED", 11)) {
        const char *reason = text[11] == ',' ? text + 12 : "";
        fail(o, MR_VPN_FAILURE_AUTHENTICATION, "the server refused the sign-in%s%s", reason[0] ? ": " : "", reason);
    } else if (!strncmp(text, "RESTART", 7) || !strncmp(text, "HALT", 4)) {
        fail(o, o->pushed ? MR_VPN_FAILURE_CONNECTION_LOST : MR_VPN_FAILURE_PROTOCOL, "the server closed the connection (%s)", text);
    } else if (!strncmp(text, "AUTH_PENDING", 12)) {
        mr_vpn_log(o->tunnel, "the server waits for more sign-in (%s)", text);
        o->hand_deadline = mr_vpn_now_ms() + 120000;
    } else if (!strncmp(text, "INFO", 4)) {
        mr_vpn_log(o->tunnel, "server: %s", text);
    }
}

/* The server's key method 2 message: [0 x4][2][random1 32][random2 32][options]... */
static int parse_server_key(key_state *ks) {
    if (ks->text_length < 4 + 1 + 64 + 2) return 0;
    if (get32(ks->text) != 0 || ks->text[4] != 2) return -1;
    size_t options_length = (size_t)(ks->text[69] << 8 | ks->text[70]);
    size_t needed = 71 + options_length;
    if (ks->text_length < needed) return 0;
    memcpy(ks->server_random1, ks->text + 5, 32);
    memcpy(ks->server_random2, ks->text + 37, 32);
    /* Anything after the options (empty strings) is not needed. */
    size_t rest = needed;
    while (rest + 2 <= ks->text_length) {
        size_t length = (size_t)(ks->text[rest] << 8 | ks->text[rest + 1]);
        if (rest + 2 + length > ks->text_length) break;
        if (length == 0 && rest + 2 == ks->text_length) {
            rest += 2;
            break;
        }
        if (length == 0) {
            rest += 2;
            continue;
        }
        break;
    }
    memmove(ks->text, ks->text + rest, ks->text_length - rest);
    ks->text_length -= rest;
    ks->server_key_received = 1;
    return 1;
}

static void promote(ovpn *o, int index);

static void pump_tls(ovpn *o, key_state *ks) {
    if (!ks->ssl) return;
    if (!SSL_is_init_finished(ks->ssl)) {
        int status = SSL_do_handshake(ks->ssl);
        if (status != 1) {
            int error = SSL_get_error(ks->ssl, status);
            flush_tls(o, ks);
            if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) return;
            long verify = SSL_get_verify_result(ks->ssl);
            if (verify != X509_V_OK) {
                fail(o, MR_VPN_FAILURE_CERTIFICATE, "the server certificate does not verify against <ca>: %s",
                     X509_verify_cert_error_string(verify));
            } else {
                fail(o, MR_VPN_FAILURE_TLS, "TLS: %s", ssl_error_text());
            }
            return;
        }
        if (check_server_certificate(o, ks->ssl) != 0) {
            fail(o, MR_VPN_FAILURE_CERTIFICATE, "%s", o->tls_failure);
            return;
        }
        if (send_key_method(o, ks) != 0) {
            fail(o, MR_VPN_FAILURE_PROTOCOL, "could not send the key exchange");
            return;
        }
    }
    for (;;) {
        if (ks->text_length >= sizeof ks->text) {
            fail(o, MR_VPN_FAILURE_PROTOCOL, "a control message is too long");
            return;
        }
        int n = SSL_read(ks->ssl, ks->text + ks->text_length, (int)(sizeof ks->text - ks->text_length));
        if (n <= 0) break;
        ks->text_length += (size_t)n;
        if (!ks->server_key_received) {
            int parsed = parse_server_key(ks);
            if (parsed < 0) {
                fail(o, MR_VPN_FAILURE_PROTOCOL, "the server's key exchange is malformed");
                return;
            }
            if (!parsed) continue;
            ks->phase = KEY_DONE;
            if (ks == &o->keys[o->primary] && !o->pushed) {
                send_control_text(o, ks, "PUSH_REQUEST");
                o->next_push_request = mr_vpn_now_ms() + 2000;
            } else {
                /* A renegotiated key: the cipher is known, use it now. */
                if (derive_data_key(o, ks) != 0) {
                    fail(o, MR_VPN_FAILURE_PROTOCOL, "could not derive the new keys");
                    return;
                }
                promote(o, (int)(ks - o->keys));
                mr_vpn_log(o->tunnel, "renegotiated (key %u)", ks->key_id);
            }
        }
        /* NUL-terminated text messages. */
        for (;;) {
            uint8_t *end = memchr(ks->text, 0, ks->text_length);
            if (!end) break;
            size_t length = (size_t)(end - ks->text) + 1;
            char message[16384];
            memcpy(message, ks->text, length);
            memmove(ks->text, ks->text + length, ks->text_length - length);
            ks->text_length -= length;
            handle_control_text(o, ks, message);
            if (!o->tunnel->running) return;
        }
    }
    flush_tls(o, ks);
}

/* ---- key states ------------------------------------------------------------- */

static int key_start(ovpn *o, key_state *ks, uint8_t key_id, uint8_t initial_opcode) {
    key_free(ks);
    memset(ks, 0, sizeof *ks);
    ks->key_id = key_id;
    ks->started = mr_vpn_now_ms();
    ks->ssl = SSL_new(o->ssl_context);
    ks->network_in = BIO_new(BIO_s_mem());
    ks->network_out = BIO_new(BIO_s_mem());
    if (!ks->ssl || !ks->network_in || !ks->network_out) return -1;
    SSL_set_bio(ks->ssl, ks->network_in, ks->network_out);
    SSL_set_connect_state(ks->ssl);
    ks->phase = KEY_TLS;
    queue_message(o, ks, initial_opcode, NULL, 0);
    ks->initial_sent = 1;
    return 0;
}

static void key_free(key_state *ks) {
    if (ks->ssl) SSL_free(ks->ssl);  /* frees the BIOs */
    ks->ssl = NULL;
    if (ks->data.ready) ovpn_data_key_free(&ks->data);
    mr_vpn_wipe(ks, sizeof *ks);
}

static key_state *key_for(ovpn *o, uint8_t key_id) {
    for (int i = 0; i < 2; i++) {
        if (o->keys[i].phase != KEY_UNUSED && o->keys[i].key_id == key_id) return &o->keys[i];
    }
    return NULL;
}

/* The new key carries traffic; the old one keeps decrypting a while. */
static void promote(ovpn *o, int index) {
    int old = o->primary;
    o->primary = index;
    if (old != index && o->keys[old].phase != KEY_UNUSED) o->keys[old].retire_at = mr_vpn_now_ms() + LAME_DUCK_MS;
    o->reneg_at = o->config.reneg_seconds > 0 ? mr_vpn_now_ms() + (int64_t)o->config.reneg_seconds * 1000 : MR_VPN_FOREVER;
}

static void start_renegotiation(ovpn *o, uint8_t key_id) {
    int slot = 1 - o->primary;
    o->next_key_id = (uint8_t)(key_id % 7 + 1);  /* 1..7, never 0 again */
    if (key_start(o, &o->keys[slot], key_id, OP_SOFT_RESET) != 0) {
        fail(o, MR_VPN_FAILURE_PROTOCOL, "could not start a new TLS session");
        return;
    }
    pump_tls(o, &o->keys[slot]);
}

/* ---- push ------------------------------------------------------------------- */

static void handle_push_reply(ovpn *o, char *options) {
    /* Gather continuations: "push-continuation 2" means more follow. */
    size_t length = strlen(options);
    if (o->push_length + length + 2 >= sizeof o->push_text) {
        fail(o, MR_VPN_FAILURE_PROTOCOL, "the pushed options are too long");
        return;
    }
    memcpy(o->push_text + o->push_length, options, length);
    o->push_length += length;
    o->push_text[o->push_length] = 0;
    if (strstr(options, "push-continuation 2")) return;

    char *text = o->push_text;
    ip4_addr_t address = {0}, netmask = {0}, gateway = {0};
    int have_address = 0, net30 = 1;
    ip6_addr_t address6;
    int prefix6 = 0, have_address6 = 0;
    char *save = NULL;
    for (char *option = strtok_r(text, ",", &save); option; option = strtok_r(NULL, ",", &save)) {
        while (*option == ' ') option++;
        char name[48] = "", a[128] = "", b[128] = "";
        sscanf(option, "%47s %127s %127s", name, a, b);
        if (!strcmp(name, "ifconfig")) {
            have_address = ip4addr_aton(a, &address) && ip4addr_aton(b, &netmask);
            gateway = netmask;  /* net30: the server's end; fixed below for subnet */
        } else if (!strcmp(name, "topology")) {
            net30 = strcmp(a, "subnet") != 0 && strcmp(a, "p2p") != 0;
            if (!strcmp(a, "p2p")) net30 = 1;
        } else if (!strcmp(name, "route-gateway")) {
            ip4addr_aton(a, &gateway);
        } else if (!strcmp(name, "ifconfig-ipv6")) {
            char *slash = strchr(a, '/');
            if (slash) {
                *slash = 0;
                prefix6 = atoi(slash + 1);
            }
            have_address6 = ip6addr_aton(a, &address6);
        } else if (!strcmp(name, "dhcp-option") && (!strcmp(a, "DNS") || !strcmp(a, "DNS6"))) {
            ip_addr_t server;
            if (ipaddr_aton(b, &server)) mr_vpn_tunnel_add_dns(o->tunnel, &server);
        } else if (!strcmp(name, "peer-id")) {
            o->peer_id = atoi(a);
        } else if (!strcmp(name, "cipher")) {
            snprintf(o->cipher, sizeof o->cipher, "%s", a);
        } else if (!strcmp(name, "ping")) {
            o->ping_interval = atoi(a);
        } else if (!strcmp(name, "ping-restart")) {
            o->ping_restart = atoi(a);
        } else if (!strcmp(name, "key-derivation") && !strcmp(a, "tls-ekm")) {
            o->ekm = 1;
        } else if (!strcmp(name, "protocol-flags")) {
            if (strstr(option, "tls-ekm")) o->ekm = 1;
        } else if (!strcmp(name, "auth-token")) {
            snprintf(o->auth_token, sizeof o->auth_token, "%s", a);
        } else if (!strcmp(name, "compress")) {
            o->compress = (!strcmp(a, "stub-v2") || !strcmp(a, "lz4-v2")) ? OVPN_COMPRESS_V2 : OVPN_COMPRESS_V1;
            if (a[0] && strcmp(a, "stub") && strcmp(a, "stub-v2") && strcmp(a, "lzo") && strcmp(a, "lz4") && strcmp(a, "lz4-v2")) {
                mr_vpn_log(o->tunnel, "compress %s pushed; this client never compresses", a);
            }
        } else if (!strcmp(name, "comp-lzo")) {
            o->compress = OVPN_COMPRESS_V1;
        } else if (!strcmp(name, "tun-mtu")) {
            o->config.tun_mtu = (uint16_t)atoi(a);
        }
    }
    o->push_length = 0;
    o->pushed = 1;
    if (!have_address && !have_address6) {
        fail(o, MR_VPN_FAILURE_PROTOCOL, "the server gave no address (ifconfig)");
        return;
    }
    if (!o->cipher[0]) snprintf(o->cipher, sizeof o->cipher, "%s", o->config.cipher[0] ? o->config.cipher : "BF-CBC");
    if (!ovpn_cipher_supported(o->cipher)) {
        fail(o, MR_VPN_FAILURE_UNSUPPORTED, "the data cipher %s is not supported", o->cipher);
        return;
    }
    if (derive_data_key(o, &o->keys[o->primary]) != 0) {
        fail(o, MR_VPN_FAILURE_PROTOCOL, "could not derive the data channel keys");
        return;
    }
    promote(o, o->primary);
    if (mr_vpn_tunnel_open_l3(o->tunnel, o->config.tun_mtu ? o->config.tun_mtu : 1500) != 0) {
        fail(o, MR_VPN_FAILURE_PROTOCOL, "could not make the tunnel's interface");
        return;
    }
    if (have_address) {
        if (net30) {
            /* "ifconfig local remote": a point-to-point pair. */
            gateway = netmask;
            IP4_ADDR(&netmask, 255, 255, 255, 255);
        }
        mr_vpn_tunnel_set_ipv4(o->tunnel, &address, &netmask, &gateway);
    }
    if (have_address6) mr_vpn_tunnel_set_ipv6(o->tunnel, &address6, prefix6);
    snprintf(o->tunnel->cipher, sizeof o->tunnel->cipher, "%s (%s)", o->cipher,
             SSL_get_version(o->keys[o->primary].ssl));
    o->phase = PHASE_CONNECTED;
    mr_vpn_log(o->tunnel, "connected: cipher %s, peer-id %d, %s keys, ping %d/%d", o->cipher, o->peer_id,
               o->ekm ? "EKM" : "PRF", o->ping_interval, o->ping_restart);
    mr_vpn_tunnel_connected(o->tunnel);
    mr_vpn_tunnel_ready(o->tunnel);
}

/* ---- the data channel ------------------------------------------------------- */

static void send_data(ovpn *o, const uint8_t *payload, size_t length) {
    key_state *ks = &o->keys[o->primary];
    if (!ks->data.ready || length > 1800) return;
    uint8_t framed[1810];
    size_t framed_length = 0;
    if (o->compress == OVPN_COMPRESS_V1) {
        framed[framed_length++] = 0xfa;  /* not compressed */
    } else if (o->compress == OVPN_COMPRESS_V2 && length && payload[0] == 0x50) {
        framed[framed_length++] = 0x50;
        framed[framed_length++] = 0x00;
    }
    memcpy(framed + framed_length, payload, length);
    framed_length += length;
    uint8_t header[4];
    size_t header_length;
    if (o->peer_id >= 0) {
        header[0] = (uint8_t)(OP_DATA_V2 << 3 | ks->key_id);
        header[1] = (uint8_t)(o->peer_id >> 16);
        header[2] = (uint8_t)(o->peer_id >> 8);
        header[3] = (uint8_t)o->peer_id;
        header_length = 4;
    } else {
        header[0] = (uint8_t)(OP_DATA_V1 << 3 | ks->key_id);
        header_length = 1;
    }
    uint8_t packet[PACKET_MAX + 128];
    size_t packet_length = ovpn_data_encrypt(&ks->data, header, header_length, framed, framed_length, packet, sizeof packet);
    if (packet_length) send_wire(o, packet, packet_length);
}

static void receive_data(ovpn *o, const uint8_t *packet, size_t length, int v2) {
    key_state *ks = key_for(o, packet[0] & 7);
    if (!ks || !ks->data.ready) return;
    size_t header_length = v2 ? 4 : 1;
    if (length < header_length) return;
    uint8_t plain[PACKET_MAX];
    size_t plain_length = ovpn_data_decrypt(&ks->data, packet, length, header_length, plain, sizeof plain);
    if (plain_length == (size_t)-1) return;
    o->last_received = mr_vpn_now_ms();
    const uint8_t *payload = plain;
    if (plain_length == 16 && !memcmp(plain, ping_magic, 16)) return;
    if (plain_length >= 17 && !memcmp(plain, occ_magic, 16)) {
        if (plain[16] == 6) fail(o, MR_VPN_FAILURE_CONNECTION_LOST, "the server is shutting down");
        return;
    }
    if (o->compress == OVPN_COMPRESS_V1 && plain_length) {
        uint8_t marker = plain[0];
        payload++;
        plain_length--;
        if (marker == 0xfb && plain_length) {
            /* lz4 v1 "swap": the first byte was moved to the end. */
            uint8_t last = plain[plain_length];
            memmove(plain + 2, plain + 1, plain_length - 1);
            plain[1] = last;
        } else if (marker != 0xfa) {
            return;  /* compressed: not supported */
        }
    } else if (o->compress == OVPN_COMPRESS_V2 && plain_length >= 2 && plain[0] == 0x50) {
        if (plain[1] != 0) return;
        payload += 2;
        plain_length -= 2;
    }
    if (plain_length && (ks != &o->keys[o->primary] || o->phase == PHASE_CONNECTED)) {
        mr_vpn_tunnel_input(o->tunnel, payload, plain_length);
    }
}

/* ---- incoming packets ---------------------------------------------------------- */

static void process_acks(key_state *ks, const uint32_t *ids, int count) {
    for (int a = 0; a < count; a++) {
        for (int i = 0; i < WINDOW; i++) {
            if (ks->out[i].used && ks->out[i].id == ids[a]) ks->out[i].used = 0;
        }
    }
}

static void add_ack(key_state *ks, uint32_t id) {
    for (int i = 0; i < ks->ack_count; i++) {
        if (ks->acks[i] == id) return;
    }
    if (ks->ack_count < MAX_ACKS) ks->acks[ks->ack_count++] = id;
}

static void deliver_in_order(ovpn *o, key_state *ks) {
    for (;;) {
        in_message *found = NULL;
        for (int i = 0; i < IN_WINDOW; i++) {
            if (ks->in[i].used && ks->in[i].id == ks->next_in_id) found = &ks->in[i];
        }
        if (!found) return;
        found->used = 0;
        ks->next_in_id++;
        if (found->opcode == OP_CONTROL && found->length && ks->ssl) {
            BIO_write(ks->network_in, found->payload, (int)found->length);
        }
    }
}

static void receive_control(ovpn *o, const uint8_t *wire, size_t length) {
    uint8_t plain[PACKET_MAX + 64];
    size_t n = ovpn_unwrap_packet(&o->wrap, wire, length, plain, sizeof plain);
    if (!n) return;  /* not from the server (tls-auth/tls-crypt) */
    uint8_t opcode = plain[0] >> 3, key_id = plain[0] & 7;
    const uint8_t *session = plain + 1;
    size_t at = 9;
    if (at >= n) return;
    int ack_count = plain[at++];
    if (ack_count > MAX_ACKS || at + (size_t)ack_count * 4 > n) return;
    uint32_t acks[MAX_ACKS];
    for (int i = 0; i < ack_count; i++, at += 4) acks[i] = get32(plain + at);
    if (ack_count) {
        if (at + 8 > n || memcmp(plain + at, o->session_id, 8) != 0) return;
        at += 8;
    }
    if (opcode == OP_HARD_RESET_SERVER) {
        if (!o->have_remote_session) {
            memcpy(o->remote_session_id, session, 8);
            o->have_remote_session = 1;
        }
    }
    if (!o->have_remote_session || memcmp(session, o->remote_session_id, 8) != 0) return;
    o->answered = 1;
    o->last_received = mr_vpn_now_ms();

    key_state *ks = key_for(o, key_id);
    if (!ks && opcode == OP_SOFT_RESET && o->phase == PHASE_CONNECTED) {
        /* The server renegotiates: a new key state, and our own soft reset. */
        start_renegotiation(o, key_id);
        ks = key_for(o, key_id);
    }
    if (!ks) return;
    process_acks(ks, acks, ack_count);
    if (opcode != OP_ACK) {
        if (at + 4 > n) return;
        uint32_t id = get32(plain + at);
        at += 4;
        add_ack(ks, id);
        if (id >= ks->next_in_id && id < ks->next_in_id + IN_WINDOW && n - at <= sizeof ks->in[0].payload) {
            int duplicate = 0;
            for (int i = 0; i < IN_WINDOW; i++) duplicate |= ks->in[i].used && ks->in[i].id == id;
            for (int i = 0; i < IN_WINDOW && !duplicate; i++) {
                if (ks->in[i].used) continue;
                ks->in[i].used = 1;
                ks->in[i].id = id;
                ks->in[i].opcode = opcode;
                ks->in[i].length = n - at;
                memcpy(ks->in[i].payload, plain + at, n - at);
                break;
            }
            deliver_in_order(o, ks);
        }
    }
    pump_tls(o, ks);
    if (o->tunnel->running) {
        flush_tls(o, ks);
        send_pending_acks(o);
    }
}

static void receive_packet(ovpn *o, const uint8_t *packet, size_t length) {
    if (length < 1) return;
    uint8_t opcode = packet[0] >> 3;
    if (opcode == OP_DATA_V2) {
        receive_data(o, packet, length, 1);
    } else if (opcode == OP_DATA_V1) {
        receive_data(o, packet, length, 0);
    } else if (opcode == OP_CONTROL || opcode == OP_ACK || opcode == OP_HARD_RESET_SERVER || opcode == OP_SOFT_RESET) {
        receive_control(o, packet, length);
    }
}

/* ---- connecting ------------------------------------------------------------------ */

static void close_socket(ovpn *o) {
    if (o->fd >= 0) close(o->fd);
    o->fd = -1;
    free(o->tcp_in);
    free(o->tcp_out);
    o->tcp_in = o->tcp_out = NULL;
    o->tcp_in_length = o->tcp_out_length = 0;
}

static void begin_session(ovpn *o) {
    for (int i = 0; i < 2; i++) key_free(&o->keys[i]);
    o->primary = 0;
    o->have_remote_session = 0;
    o->answered = 0;
    o->pushed = 0;
    o->push_length = 0;
    RAND_bytes(o->session_id, 8);
    o->phase = PHASE_HANDSHAKE;
    o->attempt_deadline = mr_vpn_now_ms() + FIRST_ANSWER_MS;
    o->last_received = mr_vpn_now_ms();
    if (key_start(o, &o->keys[0], 0, OP_HARD_RESET_CLIENT) != 0) fail(o, MR_VPN_FAILURE_PROTOCOL, "could not start TLS");
}

static void start_lookup(ovpn *o);

/* This address did not work: the next one, the next remote, or give up. */
static void next_attempt(ovpn *o, mr_vpn_failure failure, const char *why) {
    close_socket(o);
    mr_vpn_log(o->tunnel, "%s:%u: %s", o->config.remotes[o->remote_index].host, o->config.remotes[o->remote_index].port, why);
    o->address_index++;
    if (o->lookup && o->address_index < mr_vpn_lookup_count(o->lookup)) {
        o->phase = PHASE_RESOLVING;  /* connect_address on the next turn */
        return;
    }
    mr_vpn_lookup_free(o->lookup);
    o->lookup = NULL;
    o->remote_index++;
    if (o->remote_index < o->config.remote_count) {
        start_lookup(o);
        return;
    }
    fail(o, failure, "%s", why);
}

static void connect_address(ovpn *o) {
    socklen_t length = 0;
    const struct sockaddr_storage *address = mr_vpn_lookup_address(o->lookup, o->address_index, &length);
    if (!address) {
        next_attempt(o, MR_VPN_FAILURE_CONNECT, "no address left");
        return;
    }
    o->proto = o->config.remotes[o->remote_index].proto;
    o->fd = socket(address->ss_family, o->proto == OVPN_PROTO_UDP ? SOCK_DGRAM : SOCK_STREAM, 0);
    if (o->fd < 0) {
        next_attempt(o, MR_VPN_FAILURE_CONNECT, strerror(errno));
        return;
    }
    fcntl(o->fd, F_SETFL, fcntl(o->fd, F_GETFL) | O_NONBLOCK);
    fcntl(o->fd, F_SETFD, FD_CLOEXEC);
    int one = 1;
    setsockopt(o->fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    if (o->proto == OVPN_PROTO_UDP) {
        int size = 1024 * 1024;
        setsockopt(o->fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof size);
        setsockopt(o->fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof size);
    } else {
        setsockopt(o->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    }
    if (connect(o->fd, (const struct sockaddr *)address, length) != 0 && errno != EINPROGRESS) {
        next_attempt(o, MR_VPN_FAILURE_CONNECT, strerror(errno));
        return;
    }
    if (o->proto == OVPN_PROTO_TCP) {
        o->phase = PHASE_TCP_CONNECTING;
        o->attempt_deadline = mr_vpn_now_ms() + 15000;
        return;
    }
    begin_session(o);
}

static void start_lookup(ovpn *o) {
    const ovpn_remote *remote = &o->config.remotes[o->remote_index];
    o->phase = PHASE_RESOLVING;
    o->address_index = 0;
    o->lookup = mr_vpn_lookup_start(remote->host, remote->port, remote->proto == OVPN_PROTO_UDP ? SOCK_DGRAM : SOCK_STREAM);
    o->attempt_deadline = mr_vpn_now_ms() + 20000;
    if (!o->lookup) fail(o, MR_VPN_FAILURE_RESOLVE, "could not look up %s", remote->host);
}

static void on_lookup(void *context, int fd, short revents) {
    (void)fd;
    (void)revents;
    ovpn *o = context;
    if (o->phase != PHASE_RESOLVING || o->fd >= 0) return;
    if (mr_vpn_lookup_count(o->lookup) == 0) {
        char why[200];
        snprintf(why, sizeof why, "%s: %s", o->config.remotes[o->remote_index].host, mr_vpn_lookup_error(o->lookup));
        mr_vpn_lookup_free(o->lookup);
        o->lookup = NULL;
        o->remote_index++;
        if (o->remote_index < o->config.remote_count) {
            start_lookup(o);
        } else {
            fail(o, MR_VPN_FAILURE_RESOLVE, "%s", why);
        }
        return;
    }
    connect_address(o);
}

static void on_socket(void *context, int fd, short revents) {
    ovpn *o = context;
    if (o->phase == PHASE_TCP_CONNECTING) {
        if (!(revents & (POLLOUT | POLLERR | POLLHUP))) return;
        int error = 0;
        socklen_t length = sizeof error;
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length);
        if (error) {
            next_attempt(o, MR_VPN_FAILURE_CONNECT, strerror(error));
            return;
        }
        begin_session(o);
        return;
    }
    if (revents & POLLOUT && o->tcp_out_length) {
        ssize_t n = send(fd, o->tcp_out, o->tcp_out_length, 0);
        if (n > 0) {
            memmove(o->tcp_out, o->tcp_out + n, o->tcp_out_length - (size_t)n);
            o->tcp_out_length -= (size_t)n;
        }
    }
    if (!(revents & (POLLIN | POLLERR | POLLHUP))) return;
    uint8_t buffer[65536];
    for (int turns = 0; turns < 64 && o->fd >= 0 && o->tunnel->running; turns++) {
        ssize_t n = recv(o->fd, buffer, sizeof buffer, 0);
        if (n < 0) {
            if (errno == EAGAIN || errno == EINTR) return;
            if (o->phase == PHASE_CONNECTED) {
                fail(o, MR_VPN_FAILURE_CONNECTION_LOST, "%s", strerror(errno));
            } else if (o->proto == OVPN_PROTO_UDP && errno == ECONNREFUSED) {
                continue;  /* an ICMP for an earlier packet; keep listening until the deadline */
            } else {
                next_attempt(o, MR_VPN_FAILURE_CONNECT, strerror(errno));
            }
            return;
        }
        if (n == 0) {
            if (o->phase == PHASE_CONNECTED) {
                fail(o, MR_VPN_FAILURE_CONNECTION_LOST, "the server closed the connection");
            } else {
                next_attempt(o, MR_VPN_FAILURE_CONNECT, "the server closed the connection");
            }
            return;
        }
        if (o->proto == OVPN_PROTO_UDP) {
            receive_packet(o, buffer, (size_t)n);
            continue;
        }
        uint8_t *grown = realloc(o->tcp_in, o->tcp_in_length + (size_t)n);
        if (!grown) return;
        o->tcp_in = grown;
        memcpy(o->tcp_in + o->tcp_in_length, buffer, (size_t)n);
        o->tcp_in_length += (size_t)n;
        size_t at = 0;
        while (o->tcp_in && o->tcp_in_length - at >= 2) {
            size_t packet_length = (size_t)(o->tcp_in[at] << 8 | o->tcp_in[at + 1]);
            if (o->tcp_in_length - at < 2 + packet_length) break;
            receive_packet(o, o->tcp_in + at + 2, packet_length);
            if (!o->tunnel->running || !o->tcp_in) return;
            at += 2 + packet_length;
        }
        memmove(o->tcp_in, o->tcp_in + at, o->tcp_in_length - at);
        o->tcp_in_length -= at;
    }
}

/* ---- the protocol's operations ------------------------------------------------------ */

static int openvpn_start(mr_vpn_tunnel *tunnel) {
    ovpn *o = calloc(1, sizeof *o);
    if (!o) {
        mr_vpn_tunnel_fail(tunnel, MR_VPN_FAILURE_PROTOCOL, "out of memory");
        return -1;
    }
    tunnel->protocol = o;
    o->tunnel = tunnel;
    o->fd = -1;
    o->peer_id = -1;
    o->ping_interval = 10;
    o->ping_restart = 120;
    char error[256];
    if (ovpn_config_parse(tunnel->openvpn_config, tunnel->openvpn_config_length, &o->config, error, sizeof error) != 0) {
        fail(o, MR_VPN_FAILURE_CONFIGURATION, "%s", error);
        return -1;
    }
    if (o->config.ignored[0]) mr_vpn_log(tunnel, "ignored in the profile: %s", o->config.ignored);
    if (o->config.auth_user_pass && !tunnel->username) {
        fail(o, MR_VPN_FAILURE_CONFIGURATION, "this profile signs in with a user name and password (auth-user-pass)");
        return -1;
    }
    o->compress = o->config.compress;
    if (ovpn_wrap_init(&o->wrap, &o->config) != 0) {
        fail(o, MR_VPN_FAILURE_CONFIGURATION, "auth %s is not supported", o->config.auth);
        return -1;
    }
    if (setup_tls(o) != 0) {
        if (tunnel->running) fail(o, MR_VPN_FAILURE_CONFIGURATION, "TLS: %s", ssl_error_text());
        return -1;
    }
    o->next_key_id = 1;
    o->hand_deadline = mr_vpn_now_ms() + HAND_WINDOW_MS;
    start_lookup(o);
    return 0;
}

static void openvpn_add_fds(mr_vpn_tunnel *tunnel, mr_vpn_poll_set *set) {
    ovpn *o = tunnel->protocol;
    if (!o) return;
    if (o->phase == PHASE_RESOLVING && o->lookup && o->fd < 0) {
        if (mr_vpn_lookup_count(o->lookup) > 0 && o->address_index > 0) {
            connect_address(o);  /* the next address, after one failed */
            if (!tunnel->running) return;
        } else {
            mr_vpn_poll_add(set, mr_vpn_lookup_fd(o->lookup), POLLIN, on_lookup, o);
        }
    }
    if (o->fd >= 0) {
        short events = POLLIN;
        if (o->phase == PHASE_TCP_CONNECTING || o->tcp_out_length) events |= POLLOUT;
        mr_vpn_poll_add(set, o->fd, events, on_socket, o);
    }
}

static int64_t openvpn_next_deadline(mr_vpn_tunnel *tunnel) {
    ovpn *o = tunnel->protocol;
    if (!o) return MR_VPN_FOREVER;
    int64_t deadline = o->attempt_deadline;
    if (o->phase != PHASE_CONNECTED && o->hand_deadline < deadline) deadline = o->hand_deadline;
    for (int k = 0; k < 2; k++) {
        key_state *ks = &o->keys[k];
        if (ks->phase == KEY_UNUSED) continue;
        for (int i = 0; i < WINDOW; i++) {
            if (ks->out[i].used && ks->out[i].next_send < deadline) deadline = ks->out[i].next_send;
        }
        if (ks->retire_at && ks->retire_at < deadline) deadline = ks->retire_at;
    }
    if (o->phase == PHASE_CONNECTED) {
        int64_t ping = o->last_sent + (int64_t)o->ping_interval * 1000;
        if (ping < deadline) deadline = ping;
        int64_t restart = o->last_received + (int64_t)o->ping_restart * 1000;
        if (restart < deadline) deadline = restart;
        if (o->reneg_at < deadline) deadline = o->reneg_at;
    } else if (o->phase == PHASE_HANDSHAKE && o->keys[o->primary].phase == KEY_DONE && !o->pushed &&
               o->next_push_request < deadline) {
        deadline = o->next_push_request;
    }
    return deadline;
}

static void openvpn_on_time(mr_vpn_tunnel *tunnel, int64_t now) {
    ovpn *o = tunnel->protocol;
    if (!o) return;
    if (o->phase != PHASE_CONNECTED && now >= o->hand_deadline) {
        fail(o, MR_VPN_FAILURE_TIMEOUT, "no VPN connection within %d seconds", HAND_WINDOW_MS / 1000);
        return;
    }
    if (o->phase == PHASE_RESOLVING && now >= o->attempt_deadline) {
        fail(o, MR_VPN_FAILURE_RESOLVE, "looking up %s took too long", o->config.remotes[o->remote_index].host);
        return;
    }
    if (o->phase == PHASE_TCP_CONNECTING && now >= o->attempt_deadline) {
        next_attempt(o, MR_VPN_FAILURE_CONNECT, "the server did not accept the connection");
        return;
    }
    if (o->phase == PHASE_HANDSHAKE && !o->answered && now >= o->attempt_deadline) {
        next_attempt(o, MR_VPN_FAILURE_TIMEOUT, "no answer from the server");
        return;
    }
    /* Retransmissions. */
    for (int k = 0; k < 2 && tunnel->running; k++) {
        key_state *ks = &o->keys[k];
        if (ks->phase == KEY_UNUSED) continue;
        for (int i = 0; i < WINDOW; i++) {
            out_message *m = &ks->out[i];
            if (!m->used || m->next_send > now) continue;
            send_control(o, ks, m->opcode, m);
            m->interval = m->interval * 2 > 8000 ? 8000 : m->interval * 2;
            m->next_send = now + m->interval;
        }
        if (ks->retire_at && now >= ks->retire_at) key_free(ks);
    }
    if (!tunnel->running) return;
    if (o->phase == PHASE_HANDSHAKE && o->keys[o->primary].phase == KEY_DONE && !o->pushed && now >= o->next_push_request) {
        send_control_text(o, &o->keys[o->primary], "PUSH_REQUEST");
        o->next_push_request = now + 2000;
    }
    if (o->phase != PHASE_CONNECTED) return;
    if (now >= o->last_received + (int64_t)o->ping_restart * 1000) {
        fail(o, MR_VPN_FAILURE_CONNECTION_LOST, "the server stopped answering");
        return;
    }
    if (now >= o->last_sent + (int64_t)o->ping_interval * 1000) send_data(o, ping_magic, sizeof ping_magic);
    if (now >= o->reneg_at && o->keys[1 - o->primary].phase == KEY_UNUSED) {
        mr_vpn_log(tunnel, "renegotiating (reneg-sec %d)", o->config.reneg_seconds);
        start_renegotiation(o, o->next_key_id);
    }
}

static void openvpn_output(mr_vpn_tunnel *tunnel, struct pbuf *packet) {
    ovpn *o = tunnel->protocol;
    if (!o || o->phase != PHASE_CONNECTED || packet->tot_len > 1800) return;
    uint8_t bytes[1800];
    size_t length = pbuf_copy_partial(packet, bytes, packet->tot_len, 0);
    send_data(o, bytes, length);
}

static void openvpn_close(mr_vpn_tunnel *tunnel) {
    ovpn *o = tunnel->protocol;
    if (!o) return;
    if (o->phase == PHASE_CONNECTED && o->proto == OVPN_PROTO_UDP) {
        /* explicit-exit-notify, so the server lets go of us at once. */
        uint8_t exit_message[17];
        memcpy(exit_message, occ_magic, 16);
        exit_message[16] = 6;
        send_data(o, exit_message, sizeof exit_message);
    }
    close_socket(o);
    mr_vpn_lookup_free(o->lookup);
    for (int i = 0; i < 2; i++) key_free(&o->keys[i]);
    SSL_CTX_free(o->ssl_context);
    ovpn_wrap_wipe(&o->wrap);
    ovpn_config_free(&o->config);
    mr_vpn_wipe(o, sizeof *o);
    free(o);
    tunnel->protocol = NULL;
}

const mr_vpn_protocol_ops mr_vpn_openvpn_ops = {
    .name = "openvpn",
    .start = openvpn_start,
    .add_fds = openvpn_add_fds,
    .next_deadline = openvpn_next_deadline,
    .on_time = openvpn_on_time,
    .output = openvpn_output,
    .close = openvpn_close,
};
