#include "softether_pack.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "vpn_internal.h"

/* ---- SHA-0 ------------------------------------------------------------- */

static uint32_t rol(uint32_t value, int bits) { return value << bits | value >> (32 - bits); }

static void sha0_block(uint32_t state[5], const uint8_t block[64]) {
    uint32_t w[80];
    for (int t = 0; t < 16; t++) {
        w[t] = (uint32_t)block[t * 4] << 24 | (uint32_t)block[t * 4 + 1] << 16 | (uint32_t)block[t * 4 + 2] << 8 |
               block[t * 4 + 3];
    }
    for (int t = 16; t < 80; t++) w[t] = w[t - 3] ^ w[t - 8] ^ w[t - 14] ^ w[t - 16];  /* no rol: SHA-0 */
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
    for (int t = 0; t < 80; t++) {
        uint32_t f, k;
        if (t < 20) {
            f = (b & c) | (~b & d);
            k = 0x5a827999;
        } else if (t < 40) {
            f = b ^ c ^ d;
            k = 0x6ed9eba1;
        } else if (t < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8f1bbcdc;
        } else {
            f = b ^ c ^ d;
            k = 0xca62c1d6;
        }
        uint32_t temp = rol(a, 5) + f + e + k + w[t];
        e = d;
        d = c;
        c = rol(b, 30);
        b = a;
        a = temp;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    mr_vpn_wipe(w, sizeof w);
}

void mr_se_sha0(const uint8_t *bytes, size_t length, uint8_t out[20]) {
    uint32_t state[5] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
    size_t done = 0;
    for (; length - done >= 64; done += 64) sha0_block(state, bytes + done);
    uint8_t last[128] = {0};
    size_t rest = length - done;
    memcpy(last, bytes + done, rest);
    last[rest] = 0x80;
    size_t total = rest + 1 + 8 <= 64 ? 64 : 128;
    uint64_t bits = (uint64_t)length * 8;
    for (int i = 0; i < 8; i++) last[total - 1 - i] = (uint8_t)(bits >> (i * 8));
    sha0_block(state, last);
    if (total == 128) sha0_block(state, last + 64);
    mr_vpn_wipe(last, sizeof last);
    for (int i = 0; i < 5; i++) {
        out[i * 4] = (uint8_t)(state[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(state[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(state[i] >> 8);
        out[i * 4 + 3] = (uint8_t)state[i];
    }
}

void mr_se_secure_password(const char *username, size_t username_length, const char *password,
                           size_t password_length, const uint8_t random[20], uint8_t out[20]) {
    size_t length = password_length + username_length;
    uint8_t *buffer = malloc(length ? length : 1);
    if (!buffer) {
        memset(out, 0, 20);
        return;
    }
    memcpy(buffer, password, password_length);
    for (size_t i = 0; i < username_length; i++) {
        char c = username[i];
        buffer[password_length + i] = (uint8_t)(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c);
    }
    uint8_t hashed[40];
    mr_se_sha0(buffer, length, hashed);
    mr_vpn_wipe(buffer, length);
    free(buffer);
    memcpy(hashed + 20, random, 20);
    mr_se_sha0(hashed, 40, out);
    mr_vpn_wipe(hashed, sizeof hashed);
}

/* ---- PACK writing --------------------------------------------------------- */

static void put(mr_se_pack_writer *w, const void *bytes, size_t length) {
    if (w->failed) return;
    if (w->length + length > w->capacity) {
        size_t capacity = w->capacity ? w->capacity : 1024;
        while (capacity < w->length + length) capacity *= 2;
        if (capacity > 1024 * 1024) {
            w->failed = 1;
            return;
        }
        uint8_t *grown = realloc(w->bytes, capacity);
        if (!grown) {
            w->failed = 1;
            return;
        }
        w->bytes = grown;
        w->capacity = capacity;
    }
    memcpy(w->bytes + w->length, bytes, length);
    w->length += length;
}

static void put32(mr_se_pack_writer *w, uint32_t value) {
    uint8_t b[4] = {(uint8_t)(value >> 24), (uint8_t)(value >> 16), (uint8_t)(value >> 8), (uint8_t)value};
    put(w, b, 4);
}

static void element(mr_se_pack_writer *w, const char *name, uint32_t type) {
    size_t length = strlen(name);
    put32(w, (uint32_t)length + 1);  /* the name's length plus one, without its NUL */
    put(w, name, length);
    put32(w, type);
    put32(w, 1);
    w->count++;
}

void mr_se_pack_begin(mr_se_pack_writer *w) {
    memset(w, 0, sizeof *w);
    put32(w, 0);
}

void mr_se_pack_int(mr_se_pack_writer *w, const char *name, uint32_t value) {
    element(w, name, MR_SE_INT);
    put32(w, value);
}

void mr_se_pack_data(mr_se_pack_writer *w, const char *name, const void *bytes, size_t length) {
    element(w, name, MR_SE_DATA);
    put32(w, (uint32_t)length);
    if (length) put(w, bytes, length);
}

void mr_se_pack_str(mr_se_pack_writer *w, const char *name, const char *text) {
    size_t length = strlen(text);
    element(w, name, MR_SE_STR);
    put32(w, (uint32_t)length);
    if (length) put(w, text, length);
}

void mr_se_pack_unistr(mr_se_pack_writer *w, const char *name, const char *utf8) {
    size_t length = strlen(utf8) + 1;  /* the size counts the NUL */
    element(w, name, MR_SE_UNISTR);
    put32(w, (uint32_t)length);
    put(w, utf8, length);
}

const uint8_t *mr_se_pack_finish(mr_se_pack_writer *w, size_t *length) {
    if (w->failed || !w->bytes) return NULL;
    w->bytes[0] = (uint8_t)(w->count >> 24);
    w->bytes[1] = (uint8_t)(w->count >> 16);
    w->bytes[2] = (uint8_t)(w->count >> 8);
    w->bytes[3] = (uint8_t)w->count;
    *length = w->length;
    return w->bytes;
}

void mr_se_pack_free(mr_se_pack_writer *w) {
    if (w->bytes) {
        mr_vpn_wipe(w->bytes, w->capacity);
        free(w->bytes);
    }
    memset(w, 0, sizeof *w);
}

/* ---- PACK reading ----------------------------------------------------------- */

typedef struct reader {
    const uint8_t *bytes;
    size_t length;
    size_t at;
} reader;

static int get32(reader *r, uint32_t *value) {
    if (r->length - r->at < 4) return -1;
    const uint8_t *p = r->bytes + r->at;
    *value = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
    r->at += 4;
    return 0;
}

static int skip(reader *r, size_t length) {
    if (r->length - r->at < length) return -1;
    r->at += length;
    return 0;
}

/* Walks the pack; with name set, stops at that element's first value. */
static int walk(const uint8_t *bytes, size_t length, const char *name, int type, uint32_t *integer,
                const uint8_t **value, size_t *value_length) {
    reader r = {bytes, length, 0};
    uint32_t count;
    if (get32(&r, &count) != 0 || count > 4096) return -1;
    for (uint32_t e = 0; e < count; e++) {
        uint32_t name_length, element_type, values;
        if (get32(&r, &name_length) != 0 || name_length == 0 || name_length > 256) return -1;
        name_length--;
        const char *element_name = (const char *)r.bytes + r.at;
        if (skip(&r, name_length) != 0 || get32(&r, &element_type) != 0 || get32(&r, &values) != 0) return -1;
        if (element_type > MR_SE_INT64 || values == 0 || values > 65536) return -1;
        int match = name && strlen(name) == name_length && strncasecmp(name, element_name, name_length) == 0;
        for (uint32_t v = 0; v < values; v++) {
            uint32_t size = 0;
            size_t start;
            switch (element_type) {
            case MR_SE_INT:
                if (get32(&r, &size) != 0) return -1;
                if (match && v == 0) {
                    if (type != MR_SE_INT) return -1;
                    *integer = size;
                    return 0;
                }
                break;
            case MR_SE_INT64:
                if (skip(&r, 8) != 0) return -1;
                if (match && v == 0) return -1;
                break;
            default:
                if (get32(&r, &size) != 0) return -1;
                start = r.at;
                if (skip(&r, size) != 0) return -1;
                if (match && v == 0) {
                    if ((int)element_type != type) return -1;
                    if (element_type == MR_SE_UNISTR && size > 0) size--;
                    *value = r.bytes + start;
                    *value_length = size;
                    return 0;
                }
                break;
            }
        }
    }
    return name ? -1 : (r.at == r.length ? 0 : -1);
}

int mr_se_pack_validate(const uint8_t *bytes, size_t length) {
    return walk(bytes, length, NULL, 0, NULL, NULL, NULL);
}

int mr_se_pack_get(const uint8_t *bytes, size_t length, const char *name, int type, uint32_t *integer,
                   const uint8_t **value, size_t *value_length) {
    uint32_t ignored_integer;
    const uint8_t *ignored_value;
    size_t ignored_length;
    return walk(bytes, length, name, type, integer ? integer : &ignored_integer, value ? value : &ignored_value,
                value_length ? value_length : &ignored_length);
}
