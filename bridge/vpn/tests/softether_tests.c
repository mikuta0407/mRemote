/* SHA-0, the secure password and the PACK codec, against values from
 * SoftEther's own code (docs: the spec's test vectors). */
#include <stdio.h>
#include <string.h>

#include "softether_pack.h"

static int failures;
#define CHECK(condition, ...)                     \
    do {                                          \
        if (!(condition)) {                       \
            failures++;                           \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__);         \
            fprintf(stderr, "\n");                \
        }                                         \
    } while (0)

static void hex(const uint8_t *bytes, size_t length, char *out) {
    for (size_t i = 0; i < length; i++) snprintf(out + i * 2, 3, "%02x", bytes[i]);
}

static void sha0_is(const char *input, size_t length, const char *expected) {
    uint8_t digest[20];
    char text[41];
    mr_se_sha0((const uint8_t *)input, length, digest);
    hex(digest, 20, text);
    CHECK(strcmp(text, expected) == 0, "SHA0(%zu bytes) = %s", length, text);
}

int main(void) {
    sha0_is("abc", 3, "0164b8a914cd2a5e74c4f7ff082c4d97f1edf880");
    sha0_is("", 0, "f96cea198ad1dd5617ac084a3d92c6107708c0ef");
    sha0_is("passTEST", 8, "75e7d17b5a12ab756f495612bfb89bf064f5e2dc");
    /* Two blocks of padding: 56..63 bytes. */
    char long_input[200];
    memset(long_input, 'a', sizeof long_input);
    uint8_t one[20], two[20];
    mr_se_sha0((const uint8_t *)long_input, 60, one);
    mr_se_sha0((const uint8_t *)long_input, 61, two);
    CHECK(memcmp(one, two, 20) != 0, "60 and 61 bytes hash alike");

    uint8_t random[20], secure[20];
    for (int i = 0; i < 20; i++) random[i] = (uint8_t)i;
    mr_se_secure_password("test", 4, "pass", 4, random, secure);
    char text[41];
    hex(secure, 20, text);
    CHECK(strcmp(text, "4d3fc59632db41b297f8f1a7667e6b3116e453ea") == 0, "secure password %s", text);
    mr_se_secure_password("TeSt", 4, "pass", 4, random, secure);
    hex(secure, 20, text);
    CHECK(strcmp(text, "4d3fc59632db41b297f8f1a7667e6b3116e453ea") == 0, "user name case %s", text);

    /* The spec's worked example. */
    mr_se_pack_writer w;
    mr_se_pack_begin(&w);
    mr_se_pack_int(&w, "authtype", 1);
    mr_se_pack_str(&w, "method", "login");
    mr_se_pack_data(&w, "random", random, 20);
    mr_se_pack_unistr(&w, "V_Title", "ab");
    size_t length = 0;
    const uint8_t *pack = mr_se_pack_finish(&w, &length);
    static const uint8_t expected_start[] = {0, 0, 0, 4, 0, 0, 0, 9, 'a', 'u', 't', 'h', 't', 'y', 'p', 'e',
                                             0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 1};
    CHECK(pack && memcmp(pack, expected_start, sizeof expected_start) == 0, "pack bytes");
    static const uint8_t expected_end[] = {0, 0, 0, 3, 0, 0, 0, 1, 0, 0, 0, 3, 'a', 'b', 0};
    CHECK(pack && memcmp(pack + length - sizeof expected_end, expected_end, sizeof expected_end) == 0, "unistr");
    CHECK(pack && mr_se_pack_validate(pack, length) == 0, "validate");
    uint32_t integer = 0;
    const uint8_t *value;
    size_t value_length;
    CHECK(mr_se_pack_get(pack, length, "AUTHTYPE", MR_SE_INT, &integer, NULL, NULL) == 0 && integer == 1, "int");
    CHECK(mr_se_pack_get(pack, length, "method", MR_SE_STR, NULL, &value, &value_length) == 0 &&
              value_length == 5 && memcmp(value, "login", 5) == 0, "str");
    CHECK(mr_se_pack_get(pack, length, "V_Title", MR_SE_UNISTR, NULL, &value, &value_length) == 0 &&
              value_length == 2, "unistr length");
    CHECK(mr_se_pack_get(pack, length, "method", MR_SE_INT, &integer, NULL, NULL) != 0, "wrong type");
    CHECK(mr_se_pack_get(pack, length, "missing", MR_SE_INT, &integer, NULL, NULL) != 0, "missing");
    CHECK(pack && mr_se_pack_validate(pack, length - 1) != 0, "truncated");
    mr_se_pack_free(&w);

    if (failures) {
        fprintf(stderr, "%d failed\n", failures);
        return 1;
    }
    printf("softether tests passed\n");
    return 0;
}
