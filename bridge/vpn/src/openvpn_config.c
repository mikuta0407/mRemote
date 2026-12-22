#include "openvpn_config.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define MAX_ARGS 8

static void note_ignored(ovpn_config *config, const char *name) {
    size_t length = strlen(config->ignored);
    if (strstr(config->ignored, name)) return;
    if (length + strlen(name) + 2 >= sizeof config->ignored) return;
    if (length) strcat(config->ignored, ",");
    strcat(config->ignored, name);
}

/* Splits a line into arguments; quotes and backslashes as OpenVPN does. */
static int split(char *line, char *args[MAX_ARGS]) {
    int count = 0;
    char *p = line;
    while (*p && count < MAX_ARGS) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p || *p == '#' || *p == ';') break;
        char *out = p;
        args[count++] = out;
        char quote = 0;
        if (*p == '"' || *p == '\'') quote = *p++;
        while (*p) {
            if (quote && *p == quote) {
                p++;
                break;
            }
            if (!quote && isspace((unsigned char)*p)) break;
            if (*p == '\\' && quote != '\'' && p[1]) p++;
            *out++ = *p++;
        }
        if (*p) p++;
        *out = 0;
    }
    return count;
}

int ovpn_parse_static_key(const char *text, uint8_t out[256]) {
    const char *begin = strstr(text, "-----BEGIN OpenVPN Static key V1-----");
    const char *end = strstr(text, "-----END OpenVPN Static key V1-----");
    if (!begin || !end || end < begin) return -1;
    begin += strlen("-----BEGIN OpenVPN Static key V1-----");
    size_t count = 0;
    int high = -1;
    for (const char *p = begin; p < end; p++) {
        int value;
        if (*p >= '0' && *p <= '9') value = *p - '0';
        else if (*p >= 'a' && *p <= 'f') value = *p - 'a' + 10;
        else if (*p >= 'A' && *p <= 'F') value = *p - 'A' + 10;
        else if (isspace((unsigned char)*p)) continue;
        else return -1;
        if (high < 0) {
            high = value;
        } else {
            if (count >= 256) return -1;
            out[count++] = (uint8_t)(high << 4 | value);
            high = -1;
        }
    }
    return count == 256 ? 0 : -1;
}

static int parse_proto(const char *text, ovpn_proto *out) {
    if (!strcasecmp(text, "udp") || !strcasecmp(text, "udp4") || !strcasecmp(text, "udp6")) {
        *out = OVPN_PROTO_UDP;
    } else if (!strcasecmp(text, "tcp") || !strcasecmp(text, "tcp-client") || !strcasecmp(text, "tcp4") ||
               !strcasecmp(text, "tcp6") || !strcasecmp(text, "tcp4-client") || !strcasecmp(text, "tcp6-client")) {
        *out = OVPN_PROTO_TCP;
    } else {
        return -1;
    }
    return 0;
}

static int parse_port(const char *text, uint16_t *out) {
    char *end;
    long value = strtol(text, &end, 10);
    if (*end || value < 1 || value > 65535) return -1;
    *out = (uint16_t)value;
    return 0;
}

#define FAIL(...)                                    \
    do {                                             \
        snprintf(error, error_size, __VA_ARGS__);    \
        free(copy);                                  \
        return -1;                                   \
    } while (0)

int ovpn_config_parse(const char *text, size_t length, ovpn_config *config, char *error, size_t error_size) {
    memset(config, 0, sizeof *config);
    config->default_port = 1194;
    config->default_proto = OVPN_PROTO_UDP;
    config->key_direction = -1;
    strcpy(config->auth, "SHA1");
    config->reneg_seconds = 3600;
    config->tun_mtu = 1500;
    int remote_proto_set[OVPN_MAX_REMOTES] = {0};
    int remote_port_set[OVPN_MAX_REMOTES] = {0};
    int is_client = 0, dev_tun = 0, have_static_key = 0;
    char *copy = malloc(length + 1);
    if (!copy) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    memcpy(copy, text, length);
    copy[length] = 0;

    char *line = copy;
    while (line && *line) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        size_t line_length = strlen(line);
        if (line_length && line[line_length - 1] == '\r') line[line_length - 1] = 0;

        /* An inline block: <tag> ... </tag>. */
        char *trimmed = line;
        while (isspace((unsigned char)*trimmed)) trimmed++;
        if (trimmed[0] == '<' && trimmed[1] != '/') {
            char tag[32];
            char *close = strchr(trimmed, '>');
            if (!close || close - trimmed - 1 >= (long)sizeof tag) FAIL("malformed inline block");
            memcpy(tag, trimmed + 1, (size_t)(close - trimmed - 1));
            tag[close - trimmed - 1] = 0;
            char end_tag[40];
            snprintf(end_tag, sizeof end_tag, "</%s>", tag);
            char *body = next;
            char *end = body ? strstr(body, end_tag) : NULL;
            if (!end) FAIL("<%s> is not closed", tag);
            *end = 0;
            char *after = strchr(end + strlen(end_tag), '\n');
            next = after ? after + 1 : NULL;
            if (!strcmp(tag, "ca")) {
                free(config->ca);
                config->ca = strdup(body);
            } else if (!strcmp(tag, "cert")) {
                free(config->cert);
                config->cert = strdup(body);
            } else if (!strcmp(tag, "key")) {
                free(config->key);
                config->key = strdup(body);
            } else if (!strcmp(tag, "tls-auth") || !strcmp(tag, "tls-crypt")) {
                if (ovpn_parse_static_key(body, config->static_key) != 0) FAIL("the <%s> key cannot be read", tag);
                config->wrap = !strcmp(tag, "tls-auth") ? OVPN_WRAP_AUTH : OVPN_WRAP_CRYPT;
                have_static_key = 1;
            } else if (!strcmp(tag, "tls-crypt-v2")) {
                FAIL("tls-crypt-v2 is not supported yet");
            } else if (!strcmp(tag, "pkcs12")) {
                FAIL("pkcs12 is not supported yet; use <cert> and <key>");
            } else if (!strcmp(tag, "connection")) {
                FAIL("<connection> blocks are not supported; use remote lines");
            } else {
                note_ignored(config, tag);
            }
            line = next;
            continue;
        }

        char *args[MAX_ARGS];
        int count = split(line, args);
        line = next;
        if (count == 0) continue;
        const char *name = args[0];
        if (name[0] == '-' && name[1] == '-') name += 2;

        if (!strcmp(name, "client")) {
            is_client = 1;
        } else if (!strcmp(name, "tls-client")) {
            is_client = 1;
        } else if (!strcmp(name, "pull")) {
        } else if (!strcmp(name, "dev")) {
            if (count < 2) FAIL("dev needs a value");
            if (!strncmp(args[1], "tun", 3)) dev_tun = 1;
            else if (!strncmp(args[1], "tap", 3)) FAIL("dev tap is not supported yet; use the dev tun profile");
            else FAIL("dev %s is not supported", args[1]);
        } else if (!strcmp(name, "dev-type")) {
            if (count < 2 || strcmp(args[1], "tun")) FAIL("only dev-type tun is supported");
            dev_tun = 1;
        } else if (!strcmp(name, "proto")) {
            if (count < 2 || parse_proto(args[1], &config->default_proto) != 0) FAIL("proto %s is not supported", count > 1 ? args[1] : "");
        } else if (!strcmp(name, "port") || !strcmp(name, "rport")) {
            if (count < 2 || parse_port(args[1], &config->default_port) != 0) FAIL("port is not a port number");
        } else if (!strcmp(name, "remote")) {
            if (count < 2) FAIL("remote needs a host");
            if (config->remote_count >= OVPN_MAX_REMOTES) continue;
            ovpn_remote *remote = &config->remotes[config->remote_count];
            if (strlen(args[1]) >= sizeof remote->host) FAIL("remote host is too long");
            strcpy(remote->host, args[1]);
            if (count >= 3) {
                if (parse_port(args[2], &remote->port) != 0) FAIL("remote %s: not a port number", args[1]);
                remote_port_set[config->remote_count] = 1;
            }
            if (count >= 4) {
                if (parse_proto(args[3], &remote->proto) != 0) FAIL("remote %s: proto %s is not supported", args[1], args[3]);
                remote_proto_set[config->remote_count] = 1;
            }
            config->remote_count++;
        } else if (!strcmp(name, "ca") || !strcmp(name, "cert") || !strcmp(name, "key") ||
                   !strcmp(name, "tls-auth") || !strcmp(name, "tls-crypt")) {
            if (count >= 2 && strcmp(args[1], "[inline]")) {
                FAIL("%s refers to the file %s; put it inline (<%s>...</%s>) in the .ovpn", name, args[1], name, name);
            }
            if (!strcmp(name, "tls-auth") && count >= 3) config->key_direction = atoi(args[2]);
        } else if (!strcmp(name, "key-direction")) {
            if (count >= 2) config->key_direction = atoi(args[1]);
        } else if (!strcmp(name, "cipher")) {
            if (count >= 2) snprintf(config->cipher, sizeof config->cipher, "%s", args[1]);
        } else if (!strcmp(name, "data-ciphers") || !strcmp(name, "ncp-ciphers")) {
            if (count >= 2) snprintf(config->data_ciphers, sizeof config->data_ciphers, "%s", args[1]);
        } else if (!strcmp(name, "data-ciphers-fallback")) {
            if (count >= 2) snprintf(config->cipher, sizeof config->cipher, "%s", args[1]);
        } else if (!strcmp(name, "auth")) {
            if (count >= 2) snprintf(config->auth, sizeof config->auth, "%s", args[1]);
        } else if (!strcmp(name, "auth-user-pass")) {
            if (count >= 2) FAIL("auth-user-pass with a file is not supported; enter the user name and password in mRemote");
            config->auth_user_pass = 1;
        } else if (!strcmp(name, "remote-cert-tls")) {
            if (count >= 2 && !strcmp(args[1], "server")) config->remote_cert_tls_server = 1;
        } else if (!strcmp(name, "ns-cert-type")) {
            if (count >= 2 && !strcmp(args[1], "server")) config->remote_cert_tls_server = 1;
        } else if (!strcmp(name, "verify-x509-name")) {
            if (count < 2) FAIL("verify-x509-name needs a name");
            snprintf(config->verify_x509_name, sizeof config->verify_x509_name, "%s", args[1]);
            config->verify_x509_type = 1;
            if (count >= 3 && !strcmp(args[2], "name")) config->verify_x509_type = 2;
            if (count >= 3 && !strcmp(args[2], "name-prefix")) config->verify_x509_type = 3;
        } else if (!strcmp(name, "tls-version-min")) {
            if (count >= 2 && !strcmp(args[1], "1.3")) config->tls_version_min_13 = 1;
        } else if (!strcmp(name, "reneg-sec")) {
            if (count >= 2) config->reneg_seconds = atoi(args[1]);
        } else if (!strcmp(name, "comp-lzo")) {
            config->compress = OVPN_COMPRESS_V1;
        } else if (!strcmp(name, "compress")) {
            config->compress = (count >= 2 && (!strcmp(args[1], "stub-v2") || !strcmp(args[1], "lz4-v2")))
                                   ? OVPN_COMPRESS_V2 : OVPN_COMPRESS_V1;
        } else if (!strcmp(name, "tun-mtu")) {
            if (count >= 2) config->tun_mtu = (uint16_t)atoi(args[1]);
        } else if (!strcmp(name, "mssfix")) {
            if (count >= 2) config->mssfix = (uint16_t)atoi(args[1]);
        } else if (!strcmp(name, "http-proxy") || !strcmp(name, "socks-proxy")) {
            FAIL("%s is not supported", name);
        } else if (!strcmp(name, "up") || !strcmp(name, "down") || !strcmp(name, "route-up") ||
                   !strcmp(name, "tls-verify") || !strcmp(name, "auth-user-pass-verify") ||
                   !strcmp(name, "client-connect") || !strcmp(name, "plugin")) {
            note_ignored(config, name);  /* scripts never run here */
        } else if (!strcmp(name, "secret")) {
            FAIL("static key mode (secret) is not supported");
        } else if (!strcmp(name, "nobind") || !strcmp(name, "persist-key") || !strcmp(name, "persist-tun") ||
                   !strcmp(name, "resolv-retry") || !strcmp(name, "verb") || !strcmp(name, "mute") ||
                   !strcmp(name, "redirect-gateway") || !strcmp(name, "block-outside-dns") ||
                   !strcmp(name, "auth-nocache") || !strcmp(name, "setenv") || !strcmp(name, "connect-retry") ||
                   !strcmp(name, "connect-retry-max") || !strcmp(name, "server-poll-timeout") ||
                   !strcmp(name, "explicit-exit-notify") || !strcmp(name, "float") || !strcmp(name, "mute-replay-warnings") ||
                   !strcmp(name, "remote-random") || !strcmp(name, "keepalive") || !strcmp(name, "ping") ||
                   !strcmp(name, "ping-restart") || !strcmp(name, "route-method") || !strcmp(name, "route-delay") ||
                   !strcmp(name, "dhcp-option") || !strcmp(name, "route") || !strcmp(name, "tun-ipv6") ||
                   !strcmp(name, "sndbuf") || !strcmp(name, "rcvbuf") || !strcmp(name, "fast-io") ||
                   !strcmp(name, "hand-window") || !strcmp(name, "tls-timeout") || !strcmp(name, "push-peer-info") ||
                   !strcmp(name, "auth-retry") || !strcmp(name, "pull-filter") || !strcmp(name, "allow-compression") ||
                   !strcmp(name, "ignore-unknown-option") || !strcmp(name, "user") || !strcmp(name, "group") ||
                   !strcmp(name, "tls-cipher") || !strcmp(name, "tls-ciphersuites") || !strcmp(name, "key-size") ||
                   !strcmp(name, "keysize") || !strcmp(name, "link-mtu") || !strcmp(name, "fragment")) {
            if (!strcmp(name, "fragment")) FAIL("fragment is not supported");
        } else {
            note_ignored(config, name);
        }
    }
    free(copy);
    copy = NULL;

    if (!is_client) FAIL("not a client profile (client or tls-client is missing)");
    if (!dev_tun) FAIL("dev tun is missing");
    if (config->remote_count == 0) FAIL("no remote");
    if (!config->ca) FAIL("no <ca>: the server could not be verified");
    if (!config->cert != !config->key) FAIL("<cert> and <key> go together");
    if (!config->cert && !config->auth_user_pass) FAIL("neither a client certificate nor auth-user-pass");
    if (config->wrap && !have_static_key) FAIL("tls-auth or tls-crypt without its key");
    for (int i = 0; i < config->remote_count; i++) {
        if (!remote_port_set[i]) config->remotes[i].port = config->default_port;
        if (!remote_proto_set[i]) config->remotes[i].proto = config->default_proto;
    }
    return 0;
}

static void free_secret(char *text) {
    if (!text) return;
    volatile char *p = text;
    while (*p) *p++ = 0;
    free(text);
}

void ovpn_config_free(ovpn_config *config) {
    free(config->ca);
    free(config->cert);
    free_secret(config->key);
    volatile uint8_t *k = config->static_key;
    for (size_t i = 0; i < sizeof config->static_key; i++) k[i] = 0;
    config->ca = config->cert = config->key = NULL;
}
