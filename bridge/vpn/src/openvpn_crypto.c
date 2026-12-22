#include "openvpn_crypto.h"

#include <string.h>
#include <strings.h>
#include <time.h>

#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/hmac.h>
#include <openssl/kdf.h>
#include <openssl/rand.h>

static void wipe(void *bytes, size_t length) {
    OPENSSL_cleanse(bytes, length);
}

static void put32(uint8_t *p, uint32_t value) {
    p[0] = (uint8_t)(value >> 24);
    p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8);
    p[3] = (uint8_t)value;
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static int hmac(const EVP_MD *md, const uint8_t *key, size_t key_length, const uint8_t *const parts[],
                const size_t lengths[], int count, uint8_t *out) {
    EVP_MAC *mac = EVP_MAC_fetch(NULL, "HMAC", NULL);
    EVP_MAC_CTX *context = mac ? EVP_MAC_CTX_new(mac) : NULL;
    int ok = 0;
    if (context) {
        OSSL_PARAM params[] = {
            OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, (char *)EVP_MD_get0_name(md), 0),
            OSSL_PARAM_construct_end(),
        };
        size_t written = 0;
        ok = EVP_MAC_init(context, key, key_length, params);
        for (int i = 0; ok && i < count; i++) ok = EVP_MAC_update(context, parts[i], lengths[i]);
        ok = ok && EVP_MAC_final(context, out, &written, EVP_MAX_MD_SIZE);
    }
    EVP_MAC_CTX_free(context);
    EVP_MAC_free(mac);
    return ok ? 0 : -1;
}

/* ---- tls-auth / tls-crypt ------------------------------------------------ */

int ovpn_wrap_init(ovpn_wrap *wrap, const ovpn_config *config) {
    memset(wrap, 0, sizeof *wrap);
    wrap->mode = config->wrap;
    const uint8_t *key = config->static_key;
    if (wrap->mode == OVPN_WRAP_AUTH) {
        wrap->md = EVP_get_digestbyname(config->auth);
        if (!wrap->md) return -1;
        wrap->hmac_size = (size_t)EVP_MD_get_size(wrap->md);
        int out_index = config->key_direction == 1 ? 1 : 0;
        int in_index = config->key_direction == 1 ? 0 : (config->key_direction == 0 ? 1 : 0);
        if (config->key_direction == 0) out_index = 0;
        memcpy(wrap->out_hmac, key + out_index * 128 + 64, 64);
        memcpy(wrap->in_hmac, key + in_index * 128 + 64, 64);
    } else if (wrap->mode == OVPN_WRAP_CRYPT) {
        wrap->md = EVP_sha256();
        wrap->hmac_size = 32;
        memcpy(wrap->out_cipher, key + 128, 32);
        memcpy(wrap->out_hmac, key + 192, 32);
        memcpy(wrap->in_cipher, key + 0, 32);
        memcpy(wrap->in_hmac, key + 64, 32);
    }
    return 0;
}

size_t ovpn_wrap_overhead(const ovpn_wrap *wrap) {
    return wrap->mode == OVPN_WRAP_NONE ? 0 : wrap->hmac_size + 8;
}

static int ctr(const uint8_t key[32], const uint8_t iv[16], const uint8_t *in, size_t length, uint8_t *out) {
    EVP_CIPHER_CTX *context = EVP_CIPHER_CTX_new();
    int written = 0, ok = context && EVP_EncryptInit_ex(context, EVP_aes_256_ctr(), NULL, key, iv) &&
                         EVP_EncryptUpdate(context, out, &written, in, (int)length);
    EVP_CIPHER_CTX_free(context);
    return ok ? 0 : -1;
}

size_t ovpn_wrap_packet(ovpn_wrap *wrap, const uint8_t *plain, size_t length, uint8_t *out, size_t capacity) {
    if (length < 9) return 0;
    if (wrap->mode == OVPN_WRAP_NONE) {
        if (length > capacity) return 0;
        memcpy(out, plain, length);
        return length;
    }
    size_t total = length + 8 + wrap->hmac_size;
    if (total > capacity) return 0;
    uint8_t ids[8];
    put32(ids, ++wrap->out_packet_id);
    put32(ids + 4, (uint32_t)time(NULL));
    const uint8_t *rest = plain + 9;
    size_t rest_length = length - 9;
    if (wrap->mode == OVPN_WRAP_AUTH) {
        /* [op][sid][hmac][pid][time][rest], the HMAC over [pid][time][op][sid][rest]. */
        const uint8_t *parts[] = {ids, plain, rest};
        const size_t lengths[] = {8, 9, rest_length};
        memcpy(out, plain, 9);
        if (hmac(wrap->md, wrap->out_hmac, wrap->hmac_size, parts, lengths, 3, out + 9) != 0) return 0;
        memcpy(out + 9 + wrap->hmac_size, ids, 8);
        memcpy(out + 17 + wrap->hmac_size, rest, rest_length);
        return total;
    }
    /* tls-crypt: [op][sid][pid][time][tag][AES-256-CTR(rest)], the tag an
     * HMAC-SHA256 over [op][sid][pid][time][rest], its first 16 bytes the IV. */
    memcpy(out, plain, 9);
    memcpy(out + 9, ids, 8);
    const uint8_t *parts[] = {out, rest};
    const size_t lengths[] = {17, rest_length};
    uint8_t *tag = out + 17;
    if (hmac(wrap->md, wrap->out_hmac, 32, parts, lengths, 2, tag) != 0) return 0;
    if (ctr(wrap->out_cipher, tag, rest, rest_length, out + 17 + 32) != 0) return 0;
    return total;
}

size_t ovpn_unwrap_packet(ovpn_wrap *wrap, const uint8_t *wire, size_t length, uint8_t *out, size_t capacity) {
    if (wrap->mode == OVPN_WRAP_NONE) {
        if (length < 9 || length > capacity) return 0;
        memcpy(out, wire, length);
        return length;
    }
    size_t overhead = 8 + wrap->hmac_size;
    if (length < 9 + overhead || length - overhead > capacity) return 0;
    size_t rest_length = length - 9 - overhead;
    uint8_t expected[EVP_MAX_MD_SIZE];
    if (wrap->mode == OVPN_WRAP_AUTH) {
        const uint8_t *ids = wire + 9 + wrap->hmac_size;
        const uint8_t *rest = ids + 8;
        const uint8_t *parts[] = {ids, wire, rest};
        const size_t lengths[] = {8, 9, rest_length};
        if (hmac(wrap->md, wrap->in_hmac, wrap->hmac_size, parts, lengths, 3, expected) != 0) return 0;
        if (CRYPTO_memcmp(expected, wire + 9, wrap->hmac_size) != 0) return 0;
        memcpy(out, wire, 9);
        memcpy(out + 9, rest, rest_length);
        return 9 + rest_length;
    }
    const uint8_t *tag = wire + 17;
    memcpy(out, wire, 9);
    if (ctr(wrap->in_cipher, tag, wire + 17 + 32, rest_length, out + 9) != 0) return 0;
    const uint8_t *parts[] = {wire, out + 9};
    const size_t lengths[] = {17, rest_length};
    if (hmac(wrap->md, wrap->in_hmac, 32, parts, lengths, 2, expected) != 0) return 0;
    if (CRYPTO_memcmp(expected, tag, 32) != 0) return 0;
    return 9 + rest_length;
}

void ovpn_wrap_wipe(ovpn_wrap *wrap) {
    wipe(wrap, sizeof *wrap);
}

/* ---- replay ---------------------------------------------------------------- */

int ovpn_replay_check(ovpn_replay *replay, uint32_t packet_id) {
    if (packet_id == 0) return 0;
    if (packet_id > replay->highest) {
        uint32_t shift = packet_id - replay->highest;
        replay->seen = shift >= 64 ? 0 : replay->seen << shift;
        replay->seen |= 1;
        replay->highest = packet_id;
        return 1;
    }
    uint32_t back = replay->highest - packet_id;
    if (back >= 64) return 0;
    uint64_t bit = 1ull << back;
    if (replay->seen & bit) return 0;
    replay->seen |= bit;
    return 1;
}

/* ---- the data channel -------------------------------------------------------- */

static const EVP_CIPHER *cipher_named(const char *name, int *aead) {
    *aead = 0;
    if (!strcasecmp(name, "AES-256-GCM")) { *aead = 1; return EVP_aes_256_gcm(); }
    if (!strcasecmp(name, "AES-192-GCM")) { *aead = 1; return EVP_aes_192_gcm(); }
    if (!strcasecmp(name, "AES-128-GCM")) { *aead = 1; return EVP_aes_128_gcm(); }
    if (!strcasecmp(name, "CHACHA20-POLY1305")) { *aead = 1; return EVP_chacha20_poly1305(); }
    if (!strcasecmp(name, "AES-256-CBC")) return EVP_aes_256_cbc();
    if (!strcasecmp(name, "AES-192-CBC")) return EVP_aes_192_cbc();
    if (!strcasecmp(name, "AES-128-CBC")) return EVP_aes_128_cbc();
    return NULL;
}

int ovpn_cipher_supported(const char *cipher) {
    int aead;
    return cipher_named(cipher, &aead) != NULL;
}

int ovpn_data_key_init(ovpn_data_key *key, const char *cipher, const char *auth, const uint8_t key2[256]) {
    memset(key, 0, sizeof *key);
    key->cipher = cipher_named(cipher, &key->aead);
    if (!key->cipher) return -1;
    key->key_size = (size_t)EVP_CIPHER_get_key_length(key->cipher);
    /* The data channel's keys go the other way round from tls-crypt's: the
     * client sends with key 0 and receives with key 1. */
    memcpy(key->encrypt_key, key2 + 0, key->key_size);
    memcpy(key->decrypt_key, key2 + 128, key->key_size);
    if (key->aead) {
        memcpy(key->encrypt_iv, key2 + 64, 8);
        memcpy(key->decrypt_iv, key2 + 192, 8);
    } else {
        key->md = EVP_get_digestbyname(auth);
        if (!key->md) return -1;
        key->hmac_size = (size_t)EVP_MD_get_size(key->md);
        memcpy(key->encrypt_hmac, key2 + 64, key->hmac_size);
        memcpy(key->decrypt_hmac, key2 + 192, key->hmac_size);
    }
    key->encrypt_context = EVP_CIPHER_CTX_new();
    key->decrypt_context = EVP_CIPHER_CTX_new();
    if (!key->encrypt_context || !key->decrypt_context) {
        ovpn_data_key_free(key);
        return -1;
    }
    key->ready = 1;
    return 0;
}

void ovpn_data_key_free(ovpn_data_key *key) {
    EVP_CIPHER_CTX_free(key->encrypt_context);
    EVP_CIPHER_CTX_free(key->decrypt_context);
    wipe(key, sizeof *key);
}

size_t ovpn_data_encrypt(ovpn_data_key *key, const uint8_t *header, size_t header_length, const uint8_t *payload,
                         size_t length, uint8_t *out, size_t capacity) {
    if (!key->ready || key->send_packet_id == UINT32_MAX) return 0;
    uint32_t packet_id = ++key->send_packet_id;
    EVP_CIPHER_CTX *context = key->encrypt_context;
    int written = 0, final_written = 0;
    if (key->aead) {
        /* [header][packet id][tag 16][ciphertext]; AD = header (V2) + packet id. */
        size_t total = header_length + 4 + 16 + length;
        if (total > capacity) return 0;
        memcpy(out, header, header_length);
        put32(out + header_length, packet_id);
        uint8_t nonce[12];
        put32(nonce, packet_id);
        memcpy(nonce + 4, key->encrypt_iv, 8);
        const uint8_t *ad = header_length == 4 ? out : out + header_length;
        size_t ad_length = header_length == 4 ? 8 : 4;
        if (!EVP_EncryptInit_ex(context, key->cipher, NULL, key->encrypt_key, nonce) ||
            !EVP_EncryptUpdate(context, NULL, &written, ad, (int)ad_length) ||
            !EVP_EncryptUpdate(context, out + header_length + 20, &written, payload, (int)length) ||
            !EVP_EncryptFinal_ex(context, out + header_length + 20 + written, &final_written) ||
            !EVP_CIPHER_CTX_ctrl(context, EVP_CTRL_AEAD_GET_TAG, 16, out + header_length + 4)) {
            return 0;
        }
        return total;
    }
    /* [header][HMAC][IV][CBC(packet id + payload)], the HMAC over IV + ciphertext. */
    size_t block = (size_t)EVP_CIPHER_get_block_size(key->cipher);
    size_t iv_length = (size_t)EVP_CIPHER_get_iv_length(key->cipher);
    size_t plain_length = 4 + length;
    size_t cipher_length = (plain_length / block + 1) * block;
    size_t total = header_length + key->hmac_size + iv_length + cipher_length;
    if (total > capacity || plain_length > 2048) return 0;
    uint8_t plain[2052];
    put32(plain, packet_id);
    memcpy(plain + 4, payload, length);
    memcpy(out, header, header_length);
    uint8_t *iv = out + header_length + key->hmac_size;
    uint8_t *ciphertext = iv + iv_length;
    if (RAND_bytes(iv, (int)iv_length) != 1 ||
        !EVP_EncryptInit_ex(context, key->cipher, NULL, key->encrypt_key, iv) ||
        !EVP_EncryptUpdate(context, ciphertext, &written, plain, (int)plain_length) ||
        !EVP_EncryptFinal_ex(context, ciphertext + written, &final_written)) {
        wipe(plain, plain_length);
        return 0;
    }
    wipe(plain, plain_length);
    const uint8_t *parts[] = {iv};
    const size_t lengths[] = {iv_length + (size_t)(written + final_written)};
    if (hmac(key->md, key->encrypt_hmac, key->hmac_size, parts, lengths, 1, out + header_length) != 0) return 0;
    return header_length + key->hmac_size + iv_length + (size_t)(written + final_written);
}

size_t ovpn_data_decrypt(ovpn_data_key *key, const uint8_t *packet, size_t length, size_t header_length,
                         uint8_t *out, size_t capacity) {
    const size_t failed = (size_t)-1;
    if (!key->ready) return failed;
    EVP_CIPHER_CTX *context = key->decrypt_context;
    int written = 0, final_written = 0;
    if (key->aead) {
        if (length < header_length + 20) return failed;
        size_t cipher_length = length - header_length - 20;
        if (cipher_length > capacity) return failed;
        uint32_t packet_id = get32(packet + header_length);
        uint8_t nonce[12];
        put32(nonce, packet_id);
        memcpy(nonce + 4, key->decrypt_iv, 8);
        const uint8_t *ad = header_length == 4 ? packet : packet + header_length;
        size_t ad_length = header_length == 4 ? 8 : 4;
        if (!EVP_DecryptInit_ex(context, key->cipher, NULL, key->decrypt_key, nonce) ||
            !EVP_DecryptUpdate(context, NULL, &written, ad, (int)ad_length) ||
            !EVP_DecryptUpdate(context, out, &written, packet + header_length + 20, (int)cipher_length) ||
            !EVP_CIPHER_CTX_ctrl(context, EVP_CTRL_AEAD_SET_TAG, 16, (void *)(packet + header_length + 4)) ||
            EVP_DecryptFinal_ex(context, out + written, &final_written) <= 0) {
            return failed;
        }
        if (!ovpn_replay_check(&key->replay, packet_id)) return failed;
        return (size_t)(written + final_written);
    }
    size_t iv_length = (size_t)EVP_CIPHER_get_iv_length(key->cipher);
    if (length < header_length + key->hmac_size + iv_length + 16) return failed;
    const uint8_t *mac = packet + header_length;
    const uint8_t *iv = mac + key->hmac_size;
    size_t signed_length = length - header_length - key->hmac_size;
    uint8_t expected[EVP_MAX_MD_SIZE];
    const uint8_t *parts[] = {iv};
    const size_t lengths[] = {signed_length};
    if (hmac(key->md, key->decrypt_hmac, key->hmac_size, parts, lengths, 1, expected) != 0 ||
        CRYPTO_memcmp(expected, mac, key->hmac_size) != 0) {
        return failed;
    }
    size_t cipher_length = signed_length - iv_length;
    uint8_t plain[2100];
    if (cipher_length > sizeof plain || cipher_length > capacity + 4 + 16) return failed;
    if (!EVP_DecryptInit_ex(context, key->cipher, NULL, key->decrypt_key, iv) ||
        !EVP_DecryptUpdate(context, plain, &written, iv + iv_length, (int)cipher_length) ||
        EVP_DecryptFinal_ex(context, plain + written, &final_written) <= 0) {
        return failed;
    }
    size_t plain_length = (size_t)(written + final_written);
    if (plain_length < 4 || plain_length - 4 > capacity) return failed;
    if (!ovpn_replay_check(&key->replay, get32(plain))) return failed;
    memcpy(out, plain + 4, plain_length - 4);
    wipe(plain, plain_length);
    return plain_length - 4;
}

/* ---- key derivation ------------------------------------------------------------ */

int ovpn_prf(const uint8_t *secret, size_t secret_length, const char *label, const uint8_t *seed, size_t seed_length,
             uint8_t *out, size_t out_length) {
    EVP_KDF *kdf = EVP_KDF_fetch(NULL, "TLS1-PRF", NULL);
    EVP_KDF_CTX *context = kdf ? EVP_KDF_CTX_new(kdf) : NULL;
    int ok = 0;
    if (context) {
        uint8_t full_seed[256];
        size_t label_length = strlen(label);
        if (label_length + seed_length <= sizeof full_seed) {
            memcpy(full_seed, label, label_length);
            memcpy(full_seed + label_length, seed, seed_length);
            OSSL_PARAM params[] = {
                OSSL_PARAM_construct_utf8_string(OSSL_KDF_PARAM_DIGEST, "MD5-SHA1", 0),
                OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_SECRET, (void *)secret, secret_length),
                OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_SEED, full_seed, label_length + seed_length),
                OSSL_PARAM_construct_end(),
            };
            ok = EVP_KDF_derive(context, out, out_length, params) == 1;
        }
    }
    EVP_KDF_CTX_free(context);
    EVP_KDF_free(kdf);
    return ok ? 0 : -1;
}
