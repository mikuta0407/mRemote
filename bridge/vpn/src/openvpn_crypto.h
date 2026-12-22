/* OpenVPN's cryptography: the control channel's tls-auth / tls-crypt
 * wrapping, the data channel's ciphers, and the key derivation. */
#ifndef MR_VPN_OPENVPN_CRYPTO_H
#define MR_VPN_OPENVPN_CRYPTO_H

#include <stddef.h>
#include <stdint.h>

#include <openssl/evp.h>
#include <openssl/ssl.h>

#include "openvpn_config.h"

/* Static key slots: key 0 is cipher [0,64) hmac [64,128), key 1 cipher
 * [128,192) hmac [192,256). The client sends with key 1 and receives with
 * key 0 (OpenVPN's "inverse" direction), except tls-auth without
 * key-direction, which uses key 0 both ways. */

typedef struct ovpn_wrap {
    ovpn_tls_wrap mode;
    const EVP_MD *md;
    size_t hmac_size;
    uint8_t out_hmac[64];
    uint8_t in_hmac[64];
    uint8_t out_cipher[32];
    uint8_t in_cipher[32];
    uint32_t out_packet_id;
} ovpn_wrap;

int ovpn_wrap_init(ovpn_wrap *wrap, const ovpn_config *config);
/* What wrapping adds to a packet. */
size_t ovpn_wrap_overhead(const ovpn_wrap *wrap);
/* plain: [opcode][session id 8][rest]. Returns the wire length, or 0. */
size_t ovpn_wrap_packet(ovpn_wrap *wrap, const uint8_t *plain, size_t length, uint8_t *out, size_t capacity);
/* The reverse; returns the plain length, or 0 when it does not verify. */
size_t ovpn_unwrap_packet(ovpn_wrap *wrap, const uint8_t *wire, size_t length, uint8_t *out, size_t capacity);
void ovpn_wrap_wipe(ovpn_wrap *wrap);

typedef struct ovpn_replay {
    uint32_t highest;
    uint64_t seen;  /* bit i: highest - i was seen */
} ovpn_replay;

/* 1 if packet_id is new (and records it), 0 if a replay or too old. */
int ovpn_replay_check(ovpn_replay *replay, uint32_t packet_id);

typedef struct ovpn_data_key {
    int ready;
    int aead;
    const EVP_CIPHER *cipher;
    const EVP_MD *md;
    size_t key_size;
    size_t hmac_size;
    uint8_t encrypt_key[32];
    uint8_t decrypt_key[32];
    uint8_t encrypt_hmac[64];
    uint8_t decrypt_hmac[64];
    uint8_t encrypt_iv[8];   /* AEAD implicit IV */
    uint8_t decrypt_iv[8];
    EVP_CIPHER_CTX *encrypt_context;
    EVP_CIPHER_CTX *decrypt_context;
    uint32_t send_packet_id;
    ovpn_replay replay;
} ovpn_data_key;

/* cipher: "AES-256-GCM", "CHACHA20-POLY1305", "AES-128-CBC", ...; auth is
 * the HMAC digest for CBC. key2 is the 256 derived bytes. */
int ovpn_data_key_init(ovpn_data_key *key, const char *cipher, const char *auth, const uint8_t key2[256]);
void ovpn_data_key_free(ovpn_data_key *key);
/* header: the 1 (P_DATA_V1) or 4 (P_DATA_V2) bytes in front. Returns the
 * packet length (header included), or 0. */
size_t ovpn_data_encrypt(ovpn_data_key *key, const uint8_t *header, size_t header_length, const uint8_t *payload,
                         size_t length, uint8_t *out, size_t capacity);
/* packet: the whole packet, header_length its header. Returns the payload
 * length written to out, or (size_t)-1 when it does not verify or replays. */
size_t ovpn_data_decrypt(ovpn_data_key *key, const uint8_t *packet, size_t length, size_t header_length,
                         uint8_t *out, size_t capacity);
/* The cipher's name as OpenVPN writes it, if supported. */
int ovpn_cipher_supported(const char *cipher);

/* TLS 1.0's PRF (MD5 and SHA-1), as OpenVPN's key method 2 uses it. */
int ovpn_prf(const uint8_t *secret, size_t secret_length, const char *label, const uint8_t *seed, size_t seed_length,
             uint8_t *out, size_t out_length);

#endif
