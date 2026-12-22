/* SoftEther's PACK serialization and SHA-0 (docs/vpn-design.md 5), kept
 * apart from the protocol so the tests can reach them. */
#ifndef MR_VPN_SOFTETHER_PACK_H
#define MR_VPN_SOFTETHER_PACK_H

#include <stddef.h>
#include <stdint.h>

/* SHA-0 (FIPS 180, 1993): SHA-1 without the rotate in the message
 * schedule. SoftEther hashes passwords with it. */
void mr_se_sha0(const uint8_t *bytes, size_t length, uint8_t out[20]);

/* secure_password = SHA0(SHA0(password || UPPER(username)) || random). */
void mr_se_secure_password(const char *username, size_t username_length, const char *password,
                           size_t password_length, const uint8_t random[20], uint8_t out[20]);

enum { MR_SE_INT = 0, MR_SE_DATA = 1, MR_SE_STR = 2, MR_SE_UNISTR = 3, MR_SE_INT64 = 4 };

/* A PACK being written: elements are appended, the count is patched last. */
typedef struct mr_se_pack_writer {
    uint8_t *bytes;
    size_t length;
    size_t capacity;
    uint32_t count;
    int failed;
} mr_se_pack_writer;

void mr_se_pack_begin(mr_se_pack_writer *w);
void mr_se_pack_int(mr_se_pack_writer *w, const char *name, uint32_t value);
void mr_se_pack_data(mr_se_pack_writer *w, const char *name, const void *bytes, size_t length);
void mr_se_pack_str(mr_se_pack_writer *w, const char *name, const char *text);
void mr_se_pack_unistr(mr_se_pack_writer *w, const char *name, const char *utf8);
/* The finished bytes (owned by w), or NULL if anything failed. */
const uint8_t *mr_se_pack_finish(mr_se_pack_writer *w, size_t *length);
void mr_se_pack_free(mr_se_pack_writer *w);

/* Checks that bytes are a well-formed PACK: 0 or -1. */
int mr_se_pack_validate(const uint8_t *bytes, size_t length);
/* The first value of element `name` (case-insensitive) of `type`. For INT
 * the value is in *integer; for DATA, STR and UNISTR in value and value_length
 * (UNISTR without its NUL). Returns 0, or -1 when absent or another type. */
int mr_se_pack_get(const uint8_t *bytes, size_t length, const char *name, int type, uint32_t *integer,
                   const uint8_t **value, size_t *value_length);

#endif
