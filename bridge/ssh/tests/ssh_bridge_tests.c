/*
 * The SSH bridge against a real sshd (run_integration.sh starts it). Each test
 * runs one session on its own thread and plays the app's part from here:
 * answering challenges, writing to the shell, taking output.
 */

#define _DARWIN_C_SOURCE 1

#include "mremote/ssh_bridge.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static int g_failures;
static const char *g_dir;
static const char *g_user;
static uint16_t g_port;

#define CHECK(condition, ...)                                                       \
    do {                                                                            \
        if (!(condition)) {                                                         \
            fprintf(stderr, "  FAIL %s:%d: %s: ", __FILE__, __LINE__, #condition);  \
            fprintf(stderr, __VA_ARGS__);                                           \
            fprintf(stderr, "\n");                                                  \
            g_failures++;                                                           \
        }                                                                           \
    } while (0)

typedef enum { PLAN_KEY, PLAN_REJECT_HOST, PLAN_CANCEL_AUTH, PLAN_STOP_IN_AUTH } plan_kind;

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    mr_ssh_session *session;
    plan_kind plan;
    const char *key_name;      /* first key to offer */
    const char *fallback_key;  /* offered after a rejection, if any */
    const char *passphrase;

    mr_ssh_state last_state;
    mr_ssh_failure failure;
    int32_t detail;
    int connected;
    int ended;
    mr_ssh_host_key_type host_key_type;
    char host_key_name[64];
    uint32_t auth_requests;
    mr_ssh_auth_method last_rejected;
    mr_ssh_auth_method offered;

    int32_t forward_errors[4];
    int forward_reports;

    char *output;
    size_t output_length;
    size_t output_capacity;
    /* Output throttling: take at most this many bytes per call while > 0
     * and refuse all while `blocked`. */
    int blocked;
    size_t refused_calls;
    /* While set, on_output holds the run thread (setting `stalled`). */
    int stall;
    int stalled;
} harness;

static char *read_file(const char *name, size_t *length) {
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", g_dir, name);
    FILE *file = fopen(path, "rb");
    if (!file) return NULL;
    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    fseek(file, 0, SEEK_SET);
    char *data = malloc((size_t)size + 1);
    if (fread(data, 1, (size_t)size, file) != (size_t)size) {
        fclose(file);
        free(data);
        return NULL;
    }
    fclose(file);
    data[size] = 0;
    *length = (size_t)size;
    return data;
}

static void on_state(void *context, mr_ssh_state state, mr_ssh_failure failure, int32_t detail) {
    harness *h = context;
    pthread_mutex_lock(&h->lock);
    h->last_state = state;
    if (state == MR_SSH_STATE_CONNECTED) h->connected = 1;
    if (state == MR_SSH_STATE_CLOSED || state == MR_SSH_STATE_FAILED) {
        h->ended = 1;
        h->failure = failure;
        h->detail = detail;
    }
    pthread_cond_broadcast(&h->cond);
    pthread_mutex_unlock(&h->lock);
}

static void on_host_key(void *context, uint64_t id, const mr_ssh_host_key *key) {
    harness *h = context;
    h->host_key_type = key->type;
    snprintf(h->host_key_name, sizeof h->host_key_name, "%s", key->type_name);
    mr_ssh_host_key_decision decision =
        h->plan == PLAN_REJECT_HOST ? MR_SSH_HOST_KEY_REJECT : MR_SSH_HOST_KEY_ACCEPT;
    mr_ssh_status status = mr_ssh_session_answer_host_key(h->session, id, decision);
    CHECK(status == MR_SSH_STATUS_OK, "answer_host_key=%d", status);
    status = mr_ssh_session_answer_host_key(h->session, id, decision);
    CHECK(status == MR_SSH_ERROR_STALE_CHALLENGE, "second answer=%d", status);
}

static void answer_with_key(harness *h, uint64_t id, const char *name) {
    size_t length = 0;
    char *key = read_file(name, &length);
    CHECK(key != NULL, "read %s", name);
    if (!key) return;
    mr_ssh_auth_answer answer = {
        .method = MR_SSH_AUTH_PUBLICKEY,
        .secret = (const uint8_t *)key,
        .secret_length = length,
        .passphrase = (const uint8_t *)h->passphrase,
        .passphrase_length = h->passphrase ? strlen(h->passphrase) : 0,
    };
    mr_ssh_status status = mr_ssh_session_answer_auth(h->session, id, &answer);
    CHECK(status == MR_SSH_STATUS_OK, "answer_auth=%d", status);
    free(key);
}

static void on_auth_request(void *context, uint64_t id, const mr_ssh_auth_request *request) {
    harness *h = context;
    pthread_mutex_lock(&h->lock);
    h->auth_requests++;
    h->last_rejected = request->rejected;
    h->offered = request->offered;
    pthread_mutex_unlock(&h->lock);

    switch (h->plan) {
    case PLAN_CANCEL_AUTH:
        if (request->attempt > 1) {
            mr_ssh_status status = mr_ssh_session_cancel_challenge(h->session, id);
            CHECK(status == MR_SSH_STATUS_OK, "cancel=%d", status);
            return;
        }
        answer_with_key(h, id, h->key_name);
        return;
    case PLAN_STOP_IN_AUTH:
        mr_ssh_session_request_stop(h->session);
        return;
    default:
        answer_with_key(h, id, request->attempt == 1 || !h->fallback_key ? h->key_name : h->fallback_key);
        return;
    }
}

static size_t on_output(void *context, const uint8_t *bytes, size_t length) {
    harness *h = context;
    pthread_mutex_lock(&h->lock);
    while (h->stall) {
        h->stalled = 1;
        pthread_cond_broadcast(&h->cond);
        pthread_cond_wait(&h->cond, &h->lock);
    }
    if (h->blocked) {
        h->refused_calls++;
        pthread_mutex_unlock(&h->lock);
        return 0;
    }
    if (h->output_length + length + 1 > h->output_capacity) {
        size_t capacity = h->output_capacity ? h->output_capacity : 65536;
        while (capacity < h->output_length + length + 1) capacity *= 2;
        h->output = realloc(h->output, capacity);
        h->output_capacity = capacity;
    }
    memcpy(h->output + h->output_length, bytes, length);
    h->output_length += length;
    h->output[h->output_length] = 0;
    pthread_cond_broadcast(&h->cond);
    pthread_mutex_unlock(&h->lock);
    return length;
}

static void on_forward(void *context, size_t index, int32_t error) {
    harness *h = context;
    pthread_mutex_lock(&h->lock);
    if (index < 4) h->forward_errors[index] = error;
    h->forward_reports++;
    pthread_cond_broadcast(&h->cond);
    pthread_mutex_unlock(&h->lock);
}

static void *run_thread(void *argument) {
    harness *h = argument;
    mr_ssh_session_run(h->session);
    return NULL;
}

static void harness_start_with(harness *h, plan_kind plan, const char *key, uint16_t port,
                               const mr_ssh_forward *forwards, size_t forward_count);

static void harness_start(harness *h, plan_kind plan, const char *key, uint16_t port) {
    harness_start_with(h, plan, key, port, NULL, 0);
}

static void harness_start_to(harness *h, plan_kind plan, const char *key, const char *host,
                             uint16_t port, uint32_t connect_timeout_ms,
                             const mr_ssh_forward *forwards, size_t forward_count);

static void harness_start_with(harness *h, plan_kind plan, const char *key, uint16_t port,
                               const mr_ssh_forward *forwards, size_t forward_count) {
    harness_start_to(h, plan, key, "127.0.0.1", port, 5000, forwards, forward_count);
}

static void harness_start_config(harness *h, plan_kind plan, const char *key, const mr_ssh_config *config) {
    memset(h, 0, sizeof *h);
    pthread_mutex_init(&h->lock, NULL);
    pthread_cond_init(&h->cond, NULL);
    h->plan = plan;
    h->key_name = key;
    mr_ssh_callbacks callbacks = {
        .on_state = on_state,
        .on_host_key = on_host_key,
        .on_auth_request = on_auth_request,
        .on_output = on_output,
        .on_forward = on_forward,
    };
    mr_ssh_status status = mr_ssh_session_create(config, &callbacks, h, &h->session);
    CHECK(status == MR_SSH_STATUS_OK, "create=%d", status);
}

static mr_ssh_config test_config(const char *host, uint16_t port, uint32_t connect_timeout_ms) {
    mr_ssh_config config = {
        .struct_size = sizeof config,
        .host = host,
        .port = port,
        .username = g_user,
        .term = "xterm-256color",
        .columns = 80,
        .rows = 24,
        .keepalive_seconds = 5,
        .connect_timeout_ms = connect_timeout_ms,
    };
    return config;
}

static void harness_start_to(harness *h, plan_kind plan, const char *key, const char *host,
                             uint16_t port, uint32_t connect_timeout_ms,
                             const mr_ssh_forward *forwards, size_t forward_count) {
    mr_ssh_config config = {
        .struct_size = sizeof config,
        .host = host,
        .port = port,
        .username = g_user,
        .term = "xterm-256color",
        .columns = 80,
        .rows = 24,
        .keepalive_seconds = 5,
        .connect_timeout_ms = connect_timeout_ms,
        .forwards = forwards,
        .forward_count = forward_count,
    };
    harness_start_config(h, plan, key, &config);
}

static double monotonic_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

/* CPU time this process has used, in seconds. */
static double cpu_seconds(void) {
    struct rusage usage;
    getrusage(RUSAGE_SELF, &usage);
    return (double)usage.ru_utime.tv_sec + usage.ru_utime.tv_usec / 1e6 +
           (double)usage.ru_stime.tv_sec + usage.ru_stime.tv_usec / 1e6;
}

static void deadline_in(struct timespec *ts, int seconds) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    ts->tv_sec = tv.tv_sec + seconds;
    ts->tv_nsec = (long)tv.tv_usec * 1000;
}

/* Waits for the session to end, or for `needle` to appear in the output. */
static int wait_for(harness *h, const char *needle, int seconds) {
    struct timespec deadline;
    deadline_in(&deadline, seconds);
    pthread_mutex_lock(&h->lock);
    int found = 0;
    for (;;) {
        if (needle && h->output && strstr(h->output, needle)) {
            found = 1;
            break;
        }
        if (!needle && h->ended) {
            found = 1;
            break;
        }
        if (needle && h->ended) break;
        if (pthread_cond_timedwait(&h->cond, &h->lock, &deadline) != 0) break;
    }
    pthread_mutex_unlock(&h->lock);
    return found;
}

/* The bridge's test hook (MR_SSH_TEST_HOOKS): libssh2's blocks not yet
 * freed. Sessions run one at a time here, so 0 between them. */
long mr_ssh_test_libssh2_blocks(void);

static void harness_finish(harness *h, pthread_t thread) {
    pthread_join(thread, NULL);
    mr_ssh_status status = mr_ssh_session_destroy(h->session);
    CHECK(status == MR_SSH_STATUS_OK, "destroy=%d", status);
    CHECK(mr_ssh_test_libssh2_blocks() == 0, "libssh2 leaked %ld block(s)", mr_ssh_test_libssh2_blocks());
    free(h->output);
}

static void write_text(harness *h, const char *text) {
    mr_ssh_status status = mr_ssh_session_write(h->session, (const uint8_t *)text, strlen(text));
    CHECK(status == MR_SSH_STATUS_OK, "write=%d", status);
}

/* ---- tests ------------------------------------------------------------- */

static void test_key_signs_in_and_runs_a_command(const char *key, const char *passphrase) {
    printf("key sign-in with %s\n", key);
    harness h;
    harness_start(&h, PLAN_KEY, key, g_port);
    h.passphrase = passphrase;
    pthread_t thread;
    pthread_create(&thread, NULL, run_thread, &h);

    CHECK(wait_for(&h, NULL, 0) == 0 || !h.ended, "ended early");
    /* $((6*7)) so the echo of the command itself does not match. */
    write_text(&h, "echo mr-$((6*7))\n");
    CHECK(wait_for(&h, "mr-42", 15), "no command output; state=%u failure=%u detail=%d",
          h.last_state, h.failure, h.detail);
    CHECK(h.connected, "never connected");
    CHECK(h.host_key_type == MR_SSH_HOST_KEY_ED25519, "host key type %u", h.host_key_type);
    CHECK(strcmp(h.host_key_name, "ssh-ed25519") == 0, "host key name %s", h.host_key_name);
    CHECK(h.offered & MR_SSH_AUTH_PUBLICKEY, "publickey not offered (%u)", h.offered);

    write_text(&h, "exit 3\n");
    CHECK(wait_for(&h, NULL, 15), "did not end");
    CHECK(h.last_state == MR_SSH_STATE_CLOSED, "state %u", h.last_state);
    CHECK(h.failure == MR_SSH_FAILURE_NONE, "failure %u", h.failure);
    CHECK(h.detail == 3, "exit status %d", h.detail);
    harness_finish(&h, thread);
}

static void test_a_rejected_key_is_reported_and_another_tried(void) {
    printf("rejected key, then a good one\n");
    harness h;
    harness_start(&h, PLAN_KEY, "user_unknown", g_port);
    h.fallback_key = "user_ed25519";
    pthread_t thread;
    pthread_create(&thread, NULL, run_thread, &h);
    write_text(&h, "echo mr-$((6*7)); exit\n");
    CHECK(wait_for(&h, "mr-42", 15), "no output; failure=%u", h.failure);
    CHECK(h.auth_requests == 2, "auth requests %u", h.auth_requests);
    CHECK(h.last_rejected == MR_SSH_AUTH_PUBLICKEY, "rejected %u", h.last_rejected);
    wait_for(&h, NULL, 15);
    harness_finish(&h, thread);
}

static void test_cancelling_the_sign_in_closes_as_cancelled(void) {
    printf("cancel the sign-in\n");
    harness h;
    harness_start(&h, PLAN_CANCEL_AUTH, "user_unknown", g_port);
    pthread_t thread;
    pthread_create(&thread, NULL, run_thread, &h);
    CHECK(wait_for(&h, NULL, 15), "did not end");
    CHECK(h.last_state == MR_SSH_STATE_CLOSED, "state %u", h.last_state);
    CHECK(h.failure == MR_SSH_FAILURE_CANCELLED, "failure %u", h.failure);
    CHECK(!h.connected, "connected");
    harness_finish(&h, thread);
}

static void test_a_rejected_host_key_fails_before_sign_in(void) {
    printf("reject the host key\n");
    harness h;
    harness_start(&h, PLAN_REJECT_HOST, "user_ed25519", g_port);
    pthread_t thread;
    pthread_create(&thread, NULL, run_thread, &h);
    CHECK(wait_for(&h, NULL, 15), "did not end");
    CHECK(h.last_state == MR_SSH_STATE_FAILED, "state %u", h.last_state);
    CHECK(h.failure == MR_SSH_FAILURE_HOST_KEY_REJECTED, "failure %u", h.failure);
    CHECK(h.auth_requests == 0, "asked to sign in");
    harness_finish(&h, thread);
}

static void test_a_stop_during_a_challenge_ends_the_run(void) {
    printf("stop while a challenge is pending\n");
    harness h;
    harness_start(&h, PLAN_STOP_IN_AUTH, "user_ed25519", g_port);
    pthread_t thread;
    pthread_create(&thread, NULL, run_thread, &h);
    CHECK(wait_for(&h, NULL, 15), "did not end");
    CHECK(h.failure == MR_SSH_FAILURE_CANCELLED, "failure %u", h.failure);
    harness_finish(&h, thread);
}

static void test_a_refused_port_is_reported(void) {
    printf("refused connection\n");
    harness h;
    harness_start(&h, PLAN_KEY, "user_ed25519", 1);
    pthread_t thread;
    pthread_create(&thread, NULL, run_thread, &h);
    CHECK(wait_for(&h, NULL, 15), "did not end");
    CHECK(h.last_state == MR_SSH_STATE_FAILED, "state %u", h.last_state);
    CHECK(h.failure == MR_SSH_FAILURE_REFUSED, "failure %u detail %d", h.failure, h.detail);
    harness_finish(&h, thread);
}

static void test_a_resize_reaches_the_pty(void) {
    printf("resize\n");
    harness h;
    harness_start(&h, PLAN_KEY, "user_ed25519", g_port);
    pthread_t thread;
    pthread_create(&thread, NULL, run_thread, &h);
    write_text(&h, "echo ready-$((1+1))\n");
    CHECK(wait_for(&h, "ready-2", 15), "not ready");
    mr_ssh_status status = mr_ssh_session_resize(h.session, 132, 43, 0, 0);
    CHECK(status == MR_SSH_STATUS_OK, "resize=%d", status);
    usleep(300 * 1000);
    write_text(&h, "stty size; exit\n");
    CHECK(wait_for(&h, "43 132", 15), "size not applied: %s", h.output ? h.output : "");
    wait_for(&h, NULL, 15);
    harness_finish(&h, thread);
}

/* Output the caller refuses must wait, not vanish: every byte arrives once
 * reading resumes, however long the pause. */
static void test_refused_output_is_held_not_lost(void) {
    printf("backpressure\n");
    harness h;
    harness_start(&h, PLAN_KEY, "user_ed25519", g_port);
    pthread_t thread;
    pthread_create(&thread, NULL, run_thread, &h);
    write_text(&h, "stty -echo; echo go-$((2+2))\n");
    CHECK(wait_for(&h, "go-4", 15), "not ready");

    pthread_mutex_lock(&h.lock);
    h.blocked = 1;
    size_t before = h.output_length;
    pthread_mutex_unlock(&h.lock);
    const size_t total = 3u * 1024u * 1024u;
    char command[128];
    snprintf(command, sizeof command, "head -c %zu /dev/zero | tr '\\0' a; echo; echo end-$((3+3)); exit\n", total);
    write_text(&h, command);
    sleep(1);
    /* Paused, the run thread must sleep, not spin on a readable socket. */
    double cpu = cpu_seconds();
    sleep(1);
    cpu = cpu_seconds() - cpu;
    CHECK(cpu < 0.3, "%.2f s of CPU in a second while paused", cpu);
    pthread_mutex_lock(&h.lock);
    size_t refused = h.refused_calls;
    h.blocked = 0;
    pthread_mutex_unlock(&h.lock);
    CHECK(refused >= 1, "output was never offered while blocked");
    mr_ssh_session_resume_output(h.session);

    CHECK(wait_for(&h, "end-6", 30), "did not finish; state=%u failure=%u detail=%d tail=%s", h.last_state, h.failure, h.detail,
          h.output_length > 200 ? h.output + h.output_length - 200 : (h.output ? h.output : ""));
    /* The longest run of 'a': a prompt may hold the letter too. */
    size_t count = 0, run = 0;
    pthread_mutex_lock(&h.lock);
    for (size_t i = before; i < h.output_length; i++) {
        run = h.output[i] == 'a' ? run + 1 : 0;
        if (run > count) count = run;
    }
    pthread_mutex_unlock(&h.lock);
    CHECK(count == total, "got %zu of %zu bytes", count, total);
    wait_for(&h, NULL, 15);
    harness_finish(&h, thread);
}

/* An echo server on 127.0.0.1, standing in for what is behind the SSH
 * server (an RDP host, say). */
typedef struct {
    int listener;
    uint16_t port;
    /* Sent first on each connection when nonzero, to tell servers apart. */
    char tag;
} echo_server;

typedef struct {
    int fd;
    char tag;
} echo_client;

static void *echo_connection(void *argument) {
    echo_client client = *(echo_client *)argument;
    free(argument);
    int fd = client.fd;
    if (client.tag && write(fd, &client.tag, 1) != 1) {
        close(fd);
        return NULL;
    }
    {
        char buffer[16384];
        ssize_t n;
        while ((n = read(fd, buffer, sizeof buffer)) > 0) {
            ssize_t off = 0;
            while (off < n) {
                ssize_t w = write(fd, buffer + off, (size_t)(n - off));
                if (w <= 0) break;
                off += w;
            }
        }
        close(fd);
    }
    return NULL;
}

/* One thread per connection: the forward carries several at once. */
static void *echo_thread(void *argument) {
    echo_server *server = argument;
    for (;;) {
        int fd = accept(server->listener, NULL, NULL);
        if (fd < 0) return NULL;
        echo_client *client = malloc(sizeof *client);
        client->fd = fd;
        client->tag = server->tag;
        pthread_t thread;
        pthread_create(&thread, NULL, echo_connection, client);
        pthread_detach(thread);
    }
}

static uint16_t bound_port(int fd) {
    struct sockaddr_in address;
    socklen_t length = sizeof address;
    getsockname(fd, (struct sockaddr *)&address, &length);
    return ntohs(address.sin_port);
}

static int listen_loopback(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in address = { .sin_len = sizeof address, .sin_family = AF_INET,
                                   .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    if (bind(fd, (struct sockaddr *)&address, sizeof address) != 0 || listen(fd, 4) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* On all addresses, as another program's server might listen. */
static int listen_any(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in address = { .sin_len = sizeof address, .sin_family = AF_INET,
                                   .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(fd, (struct sockaddr *)&address, sizeof address) != 0 || listen(fd, 4) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int connect_loopback(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in address = { .sin_len = sizeof address, .sin_family = AF_INET,
                                   .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    if (connect(fd, (struct sockaddr *)&address, sizeof address) != 0) {
        close(fd);
        return -1;
    }
    struct timeval timeout = { .tv_sec = 10 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    return fd;
}

static void test_a_local_forward_carries_data_both_ways(void) {
    printf("port forward\n");
    echo_server server = { .listener = listen_loopback(0) };
    server.port = bound_port(server.listener);
    pthread_t echo;
    pthread_create(&echo, NULL, echo_thread, &server);

    /* A free port for the forward, one already taken, and one taken on all
     * addresses - which a bind to 127.0.0.1 alone must not steal. */
    int probe = listen_loopback(0);
    uint16_t local = bound_port(probe);
    close(probe);
    int taken = listen_loopback(0);
    uint16_t taken_port = bound_port(taken);
    int wildcard = listen_any(0);
    uint16_t wildcard_port = bound_port(wildcard);

    mr_ssh_forward forwards[3] = {
        { .local_port = local, .remote_host = "127.0.0.1", .remote_port = server.port },
        { .local_port = taken_port, .remote_host = "127.0.0.1", .remote_port = server.port },
        { .local_port = wildcard_port, .remote_host = "127.0.0.1", .remote_port = server.port },
    };
    harness h;
    harness_start_with(&h, PLAN_KEY, "user_ed25519", g_port, forwards, 3);
    pthread_t thread;
    pthread_create(&thread, NULL, run_thread, &h);
    write_text(&h, "echo fwd-$((1+2))\n");
    CHECK(wait_for(&h, "fwd-3", 15), "not connected");
    CHECK(h.forward_reports == 3, "forward reports %d", h.forward_reports);
    CHECK(h.forward_errors[0] == 0, "forward 0 error %d", h.forward_errors[0]);
    CHECK(h.forward_errors[1] == EADDRINUSE, "taken port: error %d", h.forward_errors[1]);
    CHECK(h.forward_errors[2] == EADDRINUSE, "port taken on all addresses: error %d", h.forward_errors[2]);

    /* Two connections at once, each with a megabyte through it. */
    const size_t total = 1024u * 1024u;
    for (int round = 0; round < 2; round++) {
        int a = connect_loopback(local);
        int b = connect_loopback(local);
        CHECK(a >= 0 && b >= 0, "connect through the forward");
        if (a < 0 || b < 0) break;
        uint8_t *payload = malloc(total);
        for (size_t i = 0; i < total; i++) payload[i] = (uint8_t)(i * 31 + round);
        uint8_t *echoed = malloc(total);
        int fds[2] = { a, b };
        for (int k = 0; k < 2; k++) {
            size_t sent = 0, received = 0;
            while (received < total) {
                if (sent < total) {
                    size_t chunk = total - sent < 65536 ? total - sent : 65536;
                    ssize_t w = write(fds[k], payload + sent, chunk);
                    if (w > 0) sent += (size_t)w;
                }
                ssize_t r = read(fds[k], echoed + received, total - received);
                if (r <= 0) break;
                received += (size_t)r;
            }
            CHECK(received == total, "echoed %zu of %zu", received, total);
            CHECK(memcmp(payload, echoed, total) == 0, "data changed on the way");
        }
        close(a);
        close(b);
        free(payload);
        free(echoed);
    }

    write_text(&h, "exit\n");
    wait_for(&h, NULL, 15);
    harness_finish(&h, thread);
    CHECK(connect_loopback(local) < 0, "the forward still listens after the session");
    close(taken);
    close(wildcard);
    shutdown(server.listener, SHUT_RDWR);
    close(server.listener);
    pthread_join(echo, NULL);
}

static uint16_t free_port(void) {
    int probe = listen_loopback(0);
    uint16_t port = bound_port(probe);
    close(probe);
    return port;
}

static void stop_echo_server(echo_server *server, pthread_t thread) {
    shutdown(server->listener, SHUT_RDWR);
    close(server->listener);
    pthread_join(thread, NULL);
}

/* Channels opening at the same time through different forwards each reach
 * their own destination: libssh2 keeps one open in flight per session. */
static void test_concurrent_opens_reach_their_own_destinations(void) {
    printf("concurrent forwards to different destinations\n");
    echo_server x = { .listener = listen_loopback(0), .tag = 'X' };
    echo_server y = { .listener = listen_loopback(0), .tag = 'Y' };
    x.port = bound_port(x.listener);
    y.port = bound_port(y.listener);
    pthread_t x_thread, y_thread;
    pthread_create(&x_thread, NULL, echo_thread, &x);
    pthread_create(&y_thread, NULL, echo_thread, &y);
    uint16_t local_x = free_port(), local_y = free_port();
    mr_ssh_forward forwards[2] = {
        { .local_port = local_x, .remote_host = "127.0.0.1", .remote_port = x.port },
        { .local_port = local_y, .remote_host = "127.0.0.1", .remote_port = y.port },
    };
    harness h;
    harness_start_with(&h, PLAN_KEY, "user_ed25519", g_port, forwards, 2);
    pthread_t thread;
    pthread_create(&thread, NULL, run_thread, &h);
    write_text(&h, "echo pair-$((2+5))\n");
    CHECK(wait_for(&h, "pair-7", 15), "not connected");

    /* Within the listen queues (8 each), all connected before any is read. */
    enum { PAIRS = 8 };
    for (int round = 0; round < 3; round++) {
        int fds[2 * PAIRS];
        for (int i = 0; i < PAIRS; i++) {
            fds[2 * i] = connect_loopback(local_x);
            fds[2 * i + 1] = connect_loopback(local_y);
        }
        int wrong = 0;
        for (int i = 0; i < 2 * PAIRS; i++) {
            char tag = 0;
            if (fds[i] < 0 || read(fds[i], &tag, 1) != 1) {
                CHECK(0, "connection %d got nothing", i);
                continue;
            }
            if (tag != (i % 2 ? 'Y' : 'X')) wrong++;
        }
        CHECK(wrong == 0, "%d connection(s) reached the other destination", wrong);
        for (int i = 0; i < 2 * PAIRS; i++) {
            if (fds[i] >= 0) close(fds[i]);
        }
    }

    write_text(&h, "exit\n");
    wait_for(&h, NULL, 15);
    harness_finish(&h, thread);
    stop_echo_server(&x, x_thread);
    stop_echo_server(&y, y_thread);
}

/* Past MR_SSH_MAX_TUNNELS, connections wait in the listen queue - not
 * accepted and dropped - and are served once others close. */
static void test_connections_past_the_limit_wait_their_turn(void) {
    printf("connections past the tunnel limit\n");
    echo_server server = { .listener = listen_loopback(0) };
    server.port = bound_port(server.listener);
    pthread_t echo;
    pthread_create(&echo, NULL, echo_thread, &server);
    uint16_t local = free_port();
    mr_ssh_forward forward = { .local_port = local, .remote_host = "127.0.0.1", .remote_port = server.port };
    harness h;
    harness_start_with(&h, PLAN_KEY, "user_ed25519", g_port, &forward, 1);
    pthread_t thread;
    pthread_create(&thread, NULL, run_thread, &h);
    write_text(&h, "echo limit-$((4+4))\n");
    CHECK(wait_for(&h, "limit-8", 15), "not connected");

    /* LIMIT - BURST open one by one, then 2 * BURST at once, so that the
     * limit is reached with connections still queued. */
    enum { LIMIT = MR_SSH_MAX_TUNNELS, BURST = 4, FIRST = LIMIT - BURST, TOTAL = LIMIT + BURST };
    int fds[TOTAL];
    int open_count = 0;
    for (int i = 0; i < FIRST; i++) {
        fds[i] = connect_loopback(local);
        char byte = 'p';
        if (fds[i] < 0 || write(fds[i], &byte, 1) != 1 || read(fds[i], &byte, 1) != 1 || byte != 'p') {
            CHECK(0, "tunnel %d did not echo", i);
            break;
        }
        open_count++;
    }
    CHECK(open_count == FIRST, "%d tunnels open", open_count);
    if (open_count == FIRST) {
        /* The run thread held in on_output while the burst queues up. */
        pthread_mutex_lock(&h.lock);
        h.stall = 1;
        pthread_mutex_unlock(&h.lock);
        write_text(&h, "echo stall\n");
        struct timespec deadline;
        deadline_in(&deadline, 15);
        pthread_mutex_lock(&h.lock);
        while (!h.stalled && pthread_cond_timedwait(&h.cond, &h.lock, &deadline) == 0) {}
        CHECK(h.stalled, "the run thread did not stall");
        pthread_mutex_unlock(&h.lock);
        for (int i = FIRST; i < TOTAL; i++) fds[i] = connect_loopback(local);
        pthread_mutex_lock(&h.lock);
        h.stall = 0;
        pthread_cond_broadcast(&h.cond);
        pthread_mutex_unlock(&h.lock);
        for (int i = FIRST; i < TOTAL; i++) {
            char byte = 'q';
            CHECK(fds[i] >= 0 && write(fds[i], &byte, 1) == 1, "burst connection %d", i);
        }
        usleep(500 * 1000);
        int served = 0, waiting = 0;
        for (int i = FIRST; i < TOTAL; i++) {
            struct pollfd p = { .fd = fds[i], .events = POLLIN, .revents = 0 };
            if (fds[i] < 0 || poll(&p, 1, 0) == 0) {
                waiting++;
                continue;
            }
            char byte = 0;
            CHECK(read(fds[i], &byte, 1) == 1 && byte == 'q', "burst connection %d was dropped", i);
            served++;
            fds[i] = -fds[i] - 2;  /* served: skipped below, closed at the end */
        }
        CHECK(served == BURST && waiting == BURST, "served %d, waiting %d", served, waiting);
        /* Room for the rest. */
        for (int i = 0; i < BURST; i++) close(fds[i]);
        for (int i = FIRST; i < TOTAL; i++) {
            if (fds[i] < -1) continue;
            char byte = 0;
            CHECK(fds[i] >= 0 && read(fds[i], &byte, 1) == 1 && byte == 'q', "connection %d not served", i);
        }
        for (int i = BURST; i < TOTAL; i++) {
            int fd = fds[i] < -1 ? -fds[i] - 2 : fds[i];
            if (fd >= 0) close(fd);
        }
    } else {
        for (int i = 0; i < open_count; i++) close(fds[i]);
    }

    /* The session itself is unharmed. */
    write_text(&h, "echo after-$((5+5)); exit\n");
    CHECK(wait_for(&h, "after-10", 15), "shell gone after the forwards");
    wait_for(&h, NULL, 15);
    harness_finish(&h, thread);
    stop_echo_server(&server, echo);
}

/* While the shell's output is paused, its data waits but forwards still move:
 * they share the one connection. */
static void test_a_forward_works_while_output_is_paused(void) {
    printf("forward while output is paused\n");
    echo_server server = { .listener = listen_loopback(0) };
    server.port = bound_port(server.listener);
    pthread_t echo;
    pthread_create(&echo, NULL, echo_thread, &server);
    uint16_t local = free_port();
    mr_ssh_forward forward = { .local_port = local, .remote_host = "127.0.0.1", .remote_port = server.port };
    harness h;
    harness_start_with(&h, PLAN_KEY, "user_ed25519", g_port, &forward, 1);
    pthread_t thread;
    pthread_create(&thread, NULL, run_thread, &h);
    write_text(&h, "stty -echo; echo paused-$((3+4))\n");
    CHECK(wait_for(&h, "paused-7", 15), "not connected");

    pthread_mutex_lock(&h.lock);
    h.blocked = 1;
    pthread_mutex_unlock(&h.lock);
    write_text(&h, "head -c 3000000 /dev/zero | tr '\\0' b; echo; echo done-$((4+5))\n");
    sleep(1);

    const size_t total = 256u * 1024u;
    uint8_t *payload = malloc(total), *echoed = malloc(total);
    for (size_t i = 0; i < total; i++) payload[i] = (uint8_t)(i * 7);
    int fd = connect_loopback(local);
    size_t sent = 0, received = 0;
    while (fd >= 0 && received < total) {
        if (sent < total) {
            ssize_t w = write(fd, payload + sent, total - sent < 65536 ? total - sent : 65536);
            if (w > 0) sent += (size_t)w;
        }
        ssize_t r = read(fd, echoed + received, total - received);
        if (r <= 0) break;
        received += (size_t)r;
    }
    CHECK(received == total && memcmp(payload, echoed, total) == 0, "echoed %zu of %zu", received, total);
    if (fd >= 0) close(fd);
    free(payload);
    free(echoed);

    pthread_mutex_lock(&h.lock);
    h.blocked = 0;
    pthread_mutex_unlock(&h.lock);
    mr_ssh_session_resume_output(h.session);
    CHECK(wait_for(&h, "done-9", 30), "shell output lost after the pause");
    write_text(&h, "exit\n");
    wait_for(&h, NULL, 15);
    harness_finish(&h, thread);
    stop_echo_server(&server, echo);
}

/* The bridge's test hook (MR_SSH_TEST_HOOKS) makes this name's lookup hang
 * for two seconds, then fail. */
#define SLOW_LOOKUP_HOST "slow-lookup.mremote.test"

/* A lookup that hangs does not hold up a stop, or destroy. */
static void test_a_hanging_lookup_does_not_delay_a_stop(void) {
    printf("stop during a hanging name lookup\n");
    harness h;
    harness_start_to(&h, PLAN_KEY, "user_ed25519", SLOW_LOOKUP_HOST, g_port, 30000, NULL, 0);
    pthread_t thread;
    pthread_create(&thread, NULL, run_thread, &h);
    usleep(200 * 1000);
    double start = monotonic_seconds();
    mr_ssh_session_request_stop(h.session);
    pthread_join(thread, NULL);
    double elapsed = monotonic_seconds() - start;
    CHECK(elapsed < 1.0, "run returned %.2f s after the stop", elapsed);
    CHECK(h.last_state == MR_SSH_STATE_CLOSED, "state %u", h.last_state);
    CHECK(h.failure == MR_SSH_FAILURE_CANCELLED, "failure %u", h.failure);
    CHECK(mr_ssh_session_destroy(h.session) == MR_SSH_STATUS_OK, "destroy");

    /* destroy alone, with run still in the lookup. */
    harness_start_to(&h, PLAN_KEY, "user_ed25519", SLOW_LOOKUP_HOST, g_port, 30000, NULL, 0);
    pthread_create(&thread, NULL, run_thread, &h);
    usleep(200 * 1000);
    start = monotonic_seconds();
    CHECK(mr_ssh_session_destroy(h.session) == MR_SSH_STATUS_OK, "destroy during the lookup");
    elapsed = monotonic_seconds() - start;
    CHECK(elapsed < 1.0, "destroy took %.2f s", elapsed);
    pthread_join(thread, NULL);
    /* The lookup threads finish after their sessions are gone, and clean up
     * after themselves (ASan, TSan). */
}

static void test_a_hanging_lookup_times_out(void) {
    printf("hanging name lookup past the connect timeout\n");
    harness h;
    double start = monotonic_seconds();
    harness_start_to(&h, PLAN_KEY, "user_ed25519", SLOW_LOOKUP_HOST, g_port, 500, NULL, 0);
    pthread_t thread;
    pthread_create(&thread, NULL, run_thread, &h);
    pthread_join(thread, NULL);
    double elapsed = monotonic_seconds() - start;
    CHECK(elapsed >= 0.4 && elapsed < 1.5, "ended after %.2f s", elapsed);
    CHECK(h.last_state == MR_SSH_STATE_FAILED, "state %u", h.last_state);
    CHECK(h.failure == MR_SSH_FAILURE_TIMEOUT, "failure %u", h.failure);
    CHECK(mr_ssh_session_destroy(h.session) == MR_SSH_STATUS_OK, "destroy");
}

/* A TCP relay to the sshd that can stop reading from the client, as a
 * server or network that has stopped taking data would: the bridge's socket
 * fills up. */
typedef struct {
    int listener;
    uint16_t port;
    int client, server;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int stall_up;  /* client -> server is not read */
    int closing;
    pthread_t thread, down;
} relay;

static void *relay_down(void *argument) {
    relay *r = argument;
    char buffer[16384];
    ssize_t n;
    while ((n = read(r->server, buffer, sizeof buffer)) > 0) {
        if (write(r->client, buffer, (size_t)n) != n) break;
    }
    shutdown(r->client, SHUT_WR);
    return NULL;
}

static void *relay_thread(void *argument) {
    relay *r = argument;
    int client = accept(r->listener, NULL, NULL);
    int server = client >= 0 ? connect_loopback(g_port) : -1;
    pthread_mutex_lock(&r->lock);
    r->client = client;
    r->server = server;
    pthread_mutex_unlock(&r->lock);
    if (server < 0) return NULL;
    struct timeval none = { 0 };
    setsockopt(server, SOL_SOCKET, SO_RCVTIMEO, &none, sizeof none);
    pthread_create(&r->down, NULL, relay_down, r);
    char buffer[4096];
    for (;;) {
        pthread_mutex_lock(&r->lock);
        while (r->stall_up && !r->closing) pthread_cond_wait(&r->cond, &r->lock);
        int closing = r->closing;
        pthread_mutex_unlock(&r->lock);
        if (closing) break;
        ssize_t n = read(r->client, buffer, sizeof buffer);
        if (n <= 0 || write(r->server, buffer, (size_t)n) != n) break;
    }
    shutdown(r->server, SHUT_WR);
    pthread_join(r->down, NULL);
    return NULL;
}

static void relay_start(relay *r) {
    memset(r, 0, sizeof *r);
    pthread_mutex_init(&r->lock, NULL);
    pthread_cond_init(&r->cond, NULL);
    r->client = r->server = -1;
    r->listener = socket(AF_INET, SOCK_STREAM, 0);
    /* Inherited by the accepted socket: little room on the way. */
    int small = 4096;
    setsockopt(r->listener, SOL_SOCKET, SO_RCVBUF, &small, sizeof small);
    struct sockaddr_in address = { .sin_len = sizeof address, .sin_family = AF_INET,
                                   .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    bind(r->listener, (struct sockaddr *)&address, sizeof address);
    listen(r->listener, 1);
    r->port = bound_port(r->listener);
    pthread_create(&r->thread, NULL, relay_thread, r);
}

static void relay_stop(relay *r) {
    pthread_mutex_lock(&r->lock);
    r->closing = 1;
    pthread_cond_broadcast(&r->cond);
    int client = r->client, server = r->server;
    pthread_mutex_unlock(&r->lock);
    if (client >= 0) shutdown(client, SHUT_RDWR);
    if (server >= 0) shutdown(server, SHUT_RDWR);
    shutdown(r->listener, SHUT_RDWR);
    pthread_join(r->thread, NULL);
    if (r->client >= 0) close(r->client);
    if (r->server >= 0) close(r->server);
    close(r->listener);
    pthread_mutex_destroy(&r->lock);
    pthread_cond_destroy(&r->cond);
}

/* A stop in the middle of a big paste that the far end is not taking - its
 * socket full, a packet half out - still ends the run promptly and frees
 * everything (ASan's leak check). */
static void test_a_stop_during_a_stalled_paste_is_prompt(void) {
    printf("stop during a stalled paste\n");
    relay r;
    relay_start(&r);
    harness h;
    harness_start(&h, PLAN_KEY, "user_ed25519", r.port);
    pthread_t thread;
    pthread_create(&thread, NULL, run_thread, &h);
    write_text(&h, "stty -echo; echo sleeping-$((2*4)); sleep 30\n");
    CHECK(wait_for(&h, "sleeping-8", 15), "not ready; state=%u failure=%u", h.last_state, h.failure);

    pthread_mutex_lock(&r.lock);
    r.stall_up = 1;
    pthread_mutex_unlock(&r.lock);
    /* Up to 8 MB, as fast as the input queue takes it, for a second. */
    static uint8_t chunk[65536];
    memset(chunk, 'x', sizeof chunk);
    size_t queued = 0;
    int full = 0;
    double until = monotonic_seconds() + 1.0;
    while (queued < 8u * 1024u * 1024u && monotonic_seconds() < until) {
        mr_ssh_status status = mr_ssh_session_write(h.session, chunk, sizeof chunk);
        if (status == MR_SSH_STATUS_OK) {
            queued += sizeof chunk;
        } else {
            CHECK(status == MR_SSH_ERROR_QUEUE_FULL, "write=%d", status);
            full = 1;
            usleep(10 * 1000);
        }
    }
    CHECK(full, "%zu bytes queued and the queue never filled: not stalled", queued);

    double start = monotonic_seconds();
    mr_ssh_session_request_stop(h.session);
    pthread_join(thread, NULL);
    double elapsed = monotonic_seconds() - start;
    CHECK(elapsed < 2.0, "run returned %.2f s after the stop", elapsed);
    CHECK(h.last_state == MR_SSH_STATE_CLOSED, "state %u", h.last_state);
    CHECK(h.failure == MR_SSH_FAILURE_CANCELLED, "failure %u", h.failure);
    CHECK(mr_ssh_session_destroy(h.session) == MR_SSH_STATUS_OK, "destroy");
    /* libssh2_session_free said EAGAIN here, before the send queue. */
    CHECK(mr_ssh_test_libssh2_blocks() == 0, "libssh2 leaked %ld block(s)", mr_ssh_test_libssh2_blocks());
    free(h.output);
    relay_stop(&r);
}

/* A SOCKS5 proxy for one connection (RFC 1928), playing whatever part a test
 * needs. CONNECT goes to the sshd's port on loopback, whatever the request
 * names: the test checks the name instead. */
typedef enum {
    PROXY_CARRY,         /* answers and relays */
    PROXY_WANTS_SIGN_IN, /* accepts no offered method (0xFF) */
    PROXY_REPLIES,       /* refuses the CONNECT with `reply` */
    PROXY_SILENT,        /* accepts the connection and says nothing */
    PROXY_SIGN_IN        /* RFC 1929 with user "puser" and password "ppass", then carries */
} proxy_mode;

typedef struct {
    int listener;
    uint16_t port;
    proxy_mode mode;
    uint8_t reply;
    int client, server;
    /* What the request asked for. */
    uint8_t address_type;
    char name[256];
    uint16_t target_port;
    int signed_in;
    pthread_t thread;
} socks_proxy;

static int read_exactly(int fd, uint8_t *bytes, size_t length) {
    size_t done = 0;
    while (done < length) {
        ssize_t n = read(fd, bytes + done, length - done);
        if (n <= 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

static void *proxy_down(void *argument) {
    socks_proxy *p = argument;
    char buffer[16384];
    ssize_t n;
    while ((n = read(p->server, buffer, sizeof buffer)) > 0) {
        if (write(p->client, buffer, (size_t)n) != n) break;
    }
    shutdown(p->client, SHUT_WR);
    return NULL;
}

static void *proxy_thread(void *argument) {
    socks_proxy *p = argument;
    p->client = accept(p->listener, NULL, NULL);
    if (p->client < 0) return NULL;
    struct timeval timeout = { .tv_sec = 15 };
    setsockopt(p->client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    uint8_t buffer[512];
    if (p->mode == PROXY_SILENT) {
        /* Until the bridge gives up and closes. */
        while (read(p->client, buffer, sizeof buffer) > 0) {}
        return NULL;
    }
    if (read_exactly(p->client, buffer, 2) != 0 || buffer[0] != 5 ||
        read_exactly(p->client, buffer + 2, buffer[1]) != 0) {
        return NULL;
    }
    int offered_password = memchr(buffer + 2, 2, buffer[1]) != NULL;
    uint8_t method = p->mode == PROXY_WANTS_SIGN_IN ? 0xFF : p->mode == PROXY_SIGN_IN ? (offered_password ? 2 : 0xFF) : 0;
    uint8_t choice[2] = { 5, method };
    if (write(p->client, choice, 2) != 2 || method == 0xFF) return NULL;
    if (method == 2) {
        char user[256] = "", password[256] = "";
        if (read_exactly(p->client, buffer, 2) != 0 || buffer[0] != 1 ||
            read_exactly(p->client, (uint8_t *)user, buffer[1]) != 0 ||
            read_exactly(p->client, buffer, 1) != 0 ||
            read_exactly(p->client, (uint8_t *)password, buffer[0]) != 0) {
            return NULL;
        }
        p->signed_in = strcmp(user, "puser") == 0 && strcmp(password, "ppass") == 0;
        uint8_t status[2] = { 1, p->signed_in ? 0 : 1 };
        if (write(p->client, status, 2) != 2 || !p->signed_in) return NULL;
    }
    if (read_exactly(p->client, buffer, 4) != 0) return NULL;
    p->address_type = buffer[3];
    size_t length = buffer[3] == 1 ? 4 : buffer[3] == 4 ? 16 : 0;
    if (buffer[3] == 3) {
        if (read_exactly(p->client, buffer, 1) != 0) return NULL;
        length = buffer[0];
    }
    if (read_exactly(p->client, buffer, length + 2) != 0) return NULL;
    if (p->address_type == 3) {
        memcpy(p->name, buffer, length);
        p->name[length] = '\0';
    } else {
        inet_ntop(p->address_type == 1 ? AF_INET : AF_INET6, buffer, p->name, sizeof p->name);
    }
    p->target_port = (uint16_t)(buffer[length] << 8 | buffer[length + 1]);
    /* A domain-name bound address, so the bridge must read a length too. */
    uint8_t reply[] = { 5, p->mode == PROXY_REPLIES ? p->reply : 0, 0, 3, 4, 'p', 'r', 'x', 'y', 0x12, 0x34 };
    if (p->mode == PROXY_REPLIES) {
        if (write(p->client, reply, sizeof reply) != (ssize_t)sizeof reply) {}
        return NULL;
    }
    p->server = connect_loopback(g_port);
    if (p->server < 0) return NULL;
    struct timeval none = { 0 };
    setsockopt(p->server, SOL_SOCKET, SO_RCVTIMEO, &none, sizeof none);
    setsockopt(p->client, SOL_SOCKET, SO_RCVTIMEO, &none, sizeof none);
    if (write(p->client, reply, sizeof reply) != (ssize_t)sizeof reply) return NULL;
    pthread_t down;
    pthread_create(&down, NULL, proxy_down, p);
    ssize_t n;
    while ((n = read(p->client, buffer, sizeof buffer)) > 0) {
        if (write(p->server, buffer, (size_t)n) != n) break;
    }
    shutdown(p->server, SHUT_WR);
    pthread_join(down, NULL);
    return NULL;
}

static void proxy_start(socks_proxy *p, proxy_mode mode, uint8_t reply) {
    memset(p, 0, sizeof *p);
    p->mode = mode;
    p->reply = reply;
    p->client = p->server = -1;
    p->listener = listen_loopback(0);
    p->port = bound_port(p->listener);
    pthread_create(&p->thread, NULL, proxy_thread, p);
}

static void proxy_stop(socks_proxy *p) {
    if (p->client < 0) shutdown(p->listener, SHUT_RDWR);
    pthread_join(p->thread, NULL);
    if (p->client >= 0) close(p->client);
    if (p->server >= 0) close(p->server);
    close(p->listener);
}

/* Runs one session to host through the proxy on proxy_port; returns once it
 * has ended, or after running a command when `command_runs`. */
static void run_through_proxy_as(harness *h, const char *host, uint16_t proxy_port, uint32_t timeout_ms,
                                 int command_runs, const char *user, const char *password) {
    mr_ssh_config config = test_config(host, 2222, timeout_ms);
    config.proxy_type = MR_SSH_PROXY_SOCKS5;
    config.proxy_host = "127.0.0.1";
    config.proxy_port = proxy_port;
    config.proxy_username = user;
    config.proxy_password = password;
    harness_start_config(h, PLAN_KEY, "user_ed25519", &config);
    pthread_t thread;
    pthread_create(&thread, NULL, run_thread, h);
    if (command_runs) {
        write_text(h, "echo via-proxy-$((6*7))\n");
        CHECK(wait_for(h, "via-proxy-42", 15), "no output through the proxy; state=%u failure=%u detail=%d",
              h->last_state, h->failure, h->detail);
        CHECK(h->connected, "never connected");
        write_text(h, "exit\n");
    }
    CHECK(wait_for(h, NULL, 15), "did not end");
    harness_finish(h, thread);
}

static void run_through_proxy(harness *h, const char *host, uint16_t proxy_port, uint32_t timeout_ms,
                              int command_runs) {
    run_through_proxy_as(h, host, proxy_port, timeout_ms, command_runs, NULL, NULL);
}

static void test_a_proxy_sign_in(void) {
    printf("a SOCKS5 proxy with a user name and password\n");
    socks_proxy p;
    harness h;
    proxy_start(&p, PROXY_SIGN_IN, 0);
    run_through_proxy_as(&h, "localhost", p.port, 5000, 1, "puser", "ppass");
    proxy_stop(&p);
    CHECK(p.signed_in && h.last_state == MR_SSH_STATE_CLOSED, "signed in %d state %u failure %u", p.signed_in,
          h.last_state, h.failure);

    proxy_start(&p, PROXY_SIGN_IN, 0);
    run_through_proxy_as(&h, "localhost", p.port, 5000, 0, "puser", "wrong");
    proxy_stop(&p);
    CHECK(h.failure == MR_SSH_FAILURE_PROXY && h.detail == 0xFE, "failure %u detail %d", h.failure, h.detail);

    /* Without credentials the proxy finds no method it accepts. */
    proxy_start(&p, PROXY_SIGN_IN, 0);
    run_through_proxy(&h, "localhost", p.port, 5000, 0);
    proxy_stop(&p);
    CHECK(h.failure == MR_SSH_FAILURE_PROXY && h.detail == 0xFF, "failure %u detail %d", h.failure, h.detail);
}

static void test_a_proxy_carries_the_connection(void) {
    printf("through a SOCKS5 proxy\n");
    socks_proxy p;
    harness h;
    proxy_start(&p, PROXY_CARRY, 0);
    run_through_proxy(&h, "localhost", p.port, 5000, 1);
    proxy_stop(&p);
    CHECK(h.last_state == MR_SSH_STATE_CLOSED, "state %u failure %u", h.last_state, h.failure);
    /* The name went to the proxy unresolved, with the server's port. */
    CHECK(p.address_type == 3 && strcmp(p.name, "localhost") == 0, "asked for type %u %s", p.address_type, p.name);
    CHECK(p.target_port == 2222, "port %u", p.target_port);

    proxy_start(&p, PROXY_CARRY, 0);
    run_through_proxy(&h, "127.0.0.1", p.port, 5000, 1);
    proxy_stop(&p);
    CHECK(p.address_type == 1 && strcmp(p.name, "127.0.0.1") == 0, "asked for type %u %s", p.address_type, p.name);

    proxy_start(&p, PROXY_CARRY, 0);
    run_through_proxy(&h, "::1", p.port, 5000, 1);
    proxy_stop(&p);
    CHECK(p.address_type == 4 && strcmp(p.name, "::1") == 0, "asked for type %u %s", p.address_type, p.name);
}

static void test_proxy_failures_are_reported(void) {
    printf("SOCKS5 proxy failures\n");
    socks_proxy p;
    harness h;

    proxy_start(&p, PROXY_WANTS_SIGN_IN, 0);
    run_through_proxy(&h, "localhost", p.port, 5000, 0);
    proxy_stop(&p);
    CHECK(h.last_state == MR_SSH_STATE_FAILED, "state %u", h.last_state);
    CHECK(h.failure == MR_SSH_FAILURE_PROXY && h.detail == 0xFF, "failure %u detail %d", h.failure, h.detail);

    proxy_start(&p, PROXY_REPLIES, 2); /* not allowed by its rules */
    run_through_proxy(&h, "localhost", p.port, 5000, 0);
    proxy_stop(&p);
    CHECK(h.failure == MR_SSH_FAILURE_PROXY && h.detail == 2, "failure %u detail %d", h.failure, h.detail);

    proxy_start(&p, PROXY_REPLIES, 5); /* the server refused */
    run_through_proxy(&h, "localhost", p.port, 5000, 0);
    proxy_stop(&p);
    CHECK(h.failure == MR_SSH_FAILURE_REFUSED && h.detail == 5, "failure %u detail %d", h.failure, h.detail);

    proxy_start(&p, PROXY_REPLIES, 4); /* host unreachable */
    run_through_proxy(&h, "localhost", p.port, 5000, 0);
    proxy_stop(&p);
    CHECK(h.failure == MR_SSH_FAILURE_UNREACHABLE && h.detail == 4, "failure %u detail %d", h.failure, h.detail);

    /* Nobody listening there. */
    uint16_t closed = free_port();
    run_through_proxy(&h, "localhost", closed, 5000, 0);
    CHECK(h.failure == MR_SSH_FAILURE_PROXY_UNREACHABLE && h.detail == ECONNREFUSED,
          "failure %u detail %d", h.failure, h.detail);

    double start = monotonic_seconds();
    proxy_start(&p, PROXY_SILENT, 0);
    run_through_proxy(&h, "localhost", p.port, 500, 0);
    proxy_stop(&p);
    double elapsed = monotonic_seconds() - start;
    CHECK(h.failure == MR_SSH_FAILURE_TIMEOUT, "failure %u detail %d", h.failure, h.detail);
    CHECK(elapsed < 2.0, "a silent proxy took %.2f s", elapsed);
}

static void test_a_stop_while_the_proxy_is_silent_is_prompt(void) {
    printf("stop while a SOCKS5 proxy says nothing\n");
    socks_proxy p;
    proxy_start(&p, PROXY_SILENT, 0);
    mr_ssh_config config = test_config("localhost", 22, 30000);
    config.proxy_type = MR_SSH_PROXY_SOCKS5;
    config.proxy_host = "127.0.0.1";
    config.proxy_port = p.port;
    harness h;
    harness_start_config(&h, PLAN_KEY, "user_ed25519", &config);
    pthread_t thread;
    pthread_create(&thread, NULL, run_thread, &h);
    usleep(300 * 1000);
    double start = monotonic_seconds();
    mr_ssh_session_request_stop(h.session);
    harness_finish(&h, thread);
    double elapsed = monotonic_seconds() - start;
    CHECK(elapsed < 1.0, "run returned %.2f s after the stop", elapsed);
    CHECK(h.last_state == MR_SSH_STATE_CLOSED && h.failure == MR_SSH_FAILURE_CANCELLED,
          "state %u failure %u", h.last_state, h.failure);
    proxy_stop(&p);
}

/* ---- channels (ABI 4) ---------------------------------------------------- */

#define CH_SLOTS 32

/* The harness, with output and state per channel. `base` comes first, so the
 * shared callbacks take it as theirs. */
typedef struct {
    harness base;
    char out[CH_SLOTS][8192];
    size_t out_length[CH_SLOTS];
    int opened[CH_SLOTS];
    int ended[CH_SLOTS];
    mr_ssh_channel_state end_state[CH_SLOTS];
    int32_t end_detail[CH_SLOTS];
} channel_harness;

static size_t on_channel_output(void *context, uint32_t id, const uint8_t *bytes, size_t length) {
    channel_harness *c = context;
    pthread_mutex_lock(&c->base.lock);
    if (id < CH_SLOTS) {
        size_t room = sizeof c->out[id] - 1 - c->out_length[id];
        size_t n = length < room ? length : room;
        memcpy(c->out[id] + c->out_length[id], bytes, n);
        c->out_length[id] += n;
        c->out[id][c->out_length[id]] = 0;
    }
    pthread_cond_broadcast(&c->base.cond);
    pthread_mutex_unlock(&c->base.lock);
    return length;
}

static void on_channel_state(void *context, uint32_t id, mr_ssh_channel_state state, int32_t detail) {
    channel_harness *c = context;
    pthread_mutex_lock(&c->base.lock);
    if (id < CH_SLOTS) {
        if (state == MR_SSH_CHANNEL_OPEN) c->opened[id] = 1;
        else {
            c->ended[id] = 1;
            c->end_state[id] = state;
            c->end_detail[id] = detail;
        }
    }
    pthread_cond_broadcast(&c->base.cond);
    pthread_mutex_unlock(&c->base.lock);
}

static void channel_harness_start_over(channel_harness *c, int defer_shell, int transport_fd);

static void channel_harness_start(channel_harness *c, int defer_shell) {
    channel_harness_start_over(c, defer_shell, -1);
}

/* transport_fd >= 0: the connection is that stream, not a TCP connect. */
static void channel_harness_start_over(channel_harness *c, int defer_shell, int transport_fd) {
    memset(c, 0, sizeof *c);
    harness *h = &c->base;
    pthread_mutex_init(&h->lock, NULL);
    pthread_cond_init(&h->cond, NULL);
    h->plan = PLAN_KEY;
    h->key_name = "user_ed25519";
    mr_ssh_config config = test_config("127.0.0.1", g_port, 5000);
    config.defer_shell = defer_shell;
    if (transport_fd >= 0) {
        config.use_transport = 1;
        config.transport_fd = transport_fd;
    }
    mr_ssh_callbacks callbacks = {
        .on_state = on_state,
        .on_host_key = on_host_key,
        .on_auth_request = on_auth_request,
        .on_channel_output = on_channel_output,
        .on_channel_state = on_channel_state,
    };
    mr_ssh_status status = mr_ssh_session_create(&config, &callbacks, c, &h->session);
    CHECK(status == MR_SSH_STATUS_OK, "create=%d", status);
}

/* Waits for `needle` in a channel's output, or (needle NULL) for its end. */
static int wait_channel(channel_harness *c, uint32_t id, const char *needle, int seconds) {
    struct timespec deadline;
    deadline_in(&deadline, seconds);
    pthread_mutex_lock(&c->base.lock);
    int found = 0;
    for (;;) {
        if (needle ? strstr(c->out[id], needle) != NULL : c->ended[id]) {
            found = 1;
            break;
        }
        if (pthread_cond_timedwait(&c->base.cond, &c->base.lock, &deadline) != 0) break;
    }
    pthread_mutex_unlock(&c->base.lock);
    return found;
}

static uint32_t open_channel(channel_harness *c, mr_ssh_channel_kind kind, const char *command) {
    mr_ssh_channel_config config = {
        .struct_size = sizeof config, .kind = kind, .command = command, .columns = 100, .rows = 30,
    };
    uint32_t id = 0;
    mr_ssh_status status = mr_ssh_session_open_channel(c->base.session, &config, &id);
    CHECK(status == MR_SSH_STATUS_OK && id > 0 && id < CH_SLOTS, "open_channel=%d id=%u", status, id);
    return id;
}

static void channel_write(channel_harness *c, uint32_t id, const char *text) {
    mr_ssh_status status = mr_ssh_channel_write(c->base.session, id, (const uint8_t *)text, strlen(text));
    CHECK(status == MR_SSH_STATUS_OK, "channel_write(%u)=%d", id, status);
}

static void test_shells_share_one_connection(void) {
    printf("two shells on one connection\n");
    channel_harness c;
    channel_harness_start(&c, 0);
    pthread_t thread;
    pthread_create(&thread, NULL, run_thread, &c.base);

    channel_write(&c, 0, "echo first-$((1+1))\n");
    CHECK(wait_channel(&c, 0, "first-2", 15), "first shell: %s", c.out[0]);
    CHECK(c.opened[0], "channel 0 not reported open");
    uint32_t second = open_channel(&c, MR_SSH_CHANNEL_SHELL, NULL);
    /* Queued before it opens: sent once it does. */
    channel_write(&c, second, "stty size; echo second-$((2+2))\n");
    CHECK(wait_channel(&c, second, "second-4", 15), "second shell: %s", c.out[second]);
    CHECK(strstr(c.out[second], "30 100") != NULL, "second shell's size: %s", c.out[second]);
    CHECK(strstr(c.out[0], "second-4") == NULL, "the second shell's output reached the first");
    CHECK(mr_ssh_channel_resize(c.base.session, second, 120, 40, 0, 0) == MR_SSH_STATUS_OK, "resize");
    usleep(300 * 1000);
    channel_write(&c, second, "stty size\n");
    CHECK(wait_channel(&c, second, "40 120", 15), "second shell resized: %s", c.out[second]);

    /* The first shell exits; the session lives on in the second. */
    channel_write(&c, 0, "exit 4\n");
    CHECK(wait_channel(&c, 0, NULL, 15), "first shell did not end");
    CHECK(c.end_state[0] == MR_SSH_CHANNEL_CLOSED && c.end_detail[0] == 4,
          "first shell end %u/%d", c.end_state[0], c.end_detail[0]);
    CHECK(!c.base.ended, "the session ended with a shell still open");
    CHECK(mr_ssh_channel_write(c.base.session, 0, (const uint8_t *)"x", 1) != MR_SSH_STATUS_OK,
          "wrote to an ended channel");
    channel_write(&c, second, "echo still-$((3+3))\n");
    CHECK(wait_channel(&c, second, "still-6", 15), "second shell after the first ended");

    /* Closed by the caller, as a closed tab: the last shell, so the session
     * ends too. */
    CHECK(mr_ssh_channel_close(c.base.session, second) == MR_SSH_STATUS_OK, "close");
    CHECK(wait_channel(&c, second, NULL, 15), "second shell did not end");
    CHECK(wait_for(&c.base, NULL, 15), "session did not end");
    CHECK(c.base.last_state == MR_SSH_STATE_CLOSED && c.base.failure == MR_SSH_FAILURE_NONE,
          "session end %u/%u", c.base.last_state, c.base.failure);
    harness_finish(&c.base, thread);
}

static void test_a_deferred_session_runs_a_command_then_a_shell(void) {
    printf("defer the shell; exec first\n");
    channel_harness c;
    channel_harness_start(&c, 1);
    pthread_t thread;
    pthread_create(&thread, NULL, run_thread, &c.base);

    /* Asked before the connection is up: opened once signed in. */
    uint32_t exec = open_channel(&c, MR_SSH_CHANNEL_EXEC, "echo exec-$((5*5)); echo err >&2; exit 7");
    CHECK(wait_channel(&c, exec, NULL, 15), "exec did not end");
    CHECK(c.opened[exec], "exec not reported open");
    CHECK(strstr(c.out[exec], "exec-25") && strstr(c.out[exec], "err"), "exec output: %s", c.out[exec]);
    CHECK(c.end_state[exec] == MR_SSH_CHANNEL_CLOSED && c.end_detail[exec] == 7,
          "exec end %u/%d", c.end_state[exec], c.end_detail[exec]);
    CHECK(c.base.connected && !c.base.ended, "a deferred session ended without a shell");
    CHECK(!c.opened[0], "a deferred session opened a shell");

    uint32_t shell = open_channel(&c, MR_SSH_CHANNEL_SHELL, NULL);
    channel_write(&c, shell, "echo late-$((8+1)); exit 2\n");
    CHECK(wait_channel(&c, shell, "late-9", 15), "late shell: %s", c.out[shell]);
    CHECK(wait_for(&c.base, NULL, 15), "session did not end with its shell");
    CHECK(c.base.detail == 2, "session exit status %d", c.base.detail);
    harness_finish(&c.base, thread);
}

static void test_a_refused_command_and_the_channel_limit(void) {
    printf("channel limit and a missing command\n");
    channel_harness c;
    channel_harness_start(&c, 0);
    pthread_t thread;
    pthread_create(&thread, NULL, run_thread, &c.base);
    channel_write(&c, 0, "echo up-$((1+0))\n");
    CHECK(wait_channel(&c, 0, "up-1", 15), "not up");

    uint32_t missing = open_channel(&c, MR_SSH_CHANNEL_EXEC, "mremote-no-such-command-xyz");
    CHECK(wait_channel(&c, missing, NULL, 15), "missing command did not end");
    CHECK(c.end_state[missing] == MR_SSH_CHANNEL_CLOSED && c.end_detail[missing] == 127,
          "missing command end %u/%d", c.end_state[missing], c.end_detail[missing]);

    /* The first shell plus fifteen fill the table. */
    uint32_t ids[MR_SSH_MAX_CHANNELS];
    size_t count = 0;
    mr_ssh_channel_config config = { .struct_size = sizeof config, .kind = MR_SSH_CHANNEL_EXEC,
                                     .command = "sleep 5" };
    for (;;) {
        uint32_t id = 0;
        mr_ssh_status status = mr_ssh_session_open_channel(c.base.session, &config, &id);
        if (status != MR_SSH_STATUS_OK) {
            CHECK(status == MR_SSH_ERROR_QUEUE_FULL, "past the limit=%d", status);
            break;
        }
        CHECK(count < MR_SSH_MAX_CHANNELS, "more than the limit opened");
        if (count >= MR_SSH_MAX_CHANNELS) break;
        ids[count++] = id;
    }
    CHECK(count == MR_SSH_MAX_CHANNELS - 1, "opened %zu besides the shell", count);
    for (size_t i = 0; i < count; i++) mr_ssh_channel_close(c.base.session, ids[i]);
    mr_ssh_channel_config bad = { .struct_size = sizeof bad, .kind = MR_SSH_CHANNEL_SHELL, .columns = 0, .rows = 1 };
    uint32_t id = 0;
    CHECK(mr_ssh_session_open_channel(c.base.session, &bad, &id) == MR_SSH_ERROR_INVALID_ARGUMENT, "bad size");
    CHECK(mr_ssh_channel_close(c.base.session, 999) == MR_SSH_ERROR_INVALID_ARGUMENT, "unknown channel");

    /* A stop with channels open ends everything at once. */
    mr_ssh_session_request_stop(c.base.session);
    CHECK(wait_for(&c.base, NULL, 15), "did not stop");
    CHECK(c.base.failure == MR_SSH_FAILURE_CANCELLED, "failure %u", c.base.failure);
    harness_finish(&c.base, thread);
}

/* Reads the stream until EOF or the deadline; returns whether EOF came. */
static int stream_reaches_eof(int fd, int seconds) {
    double until = monotonic_seconds() + seconds;
    char buffer[256];
    while (monotonic_seconds() < until) {
        struct pollfd p = { .fd = fd, .events = POLLIN, .revents = 0 };
        if (poll(&p, 1, 200) <= 0) continue;
        ssize_t n = read(fd, buffer, sizeof buffer);
        if (n == 0) return 1;
        if (n < 0 && errno != EAGAIN && errno != EINTR) return 1;
    }
    return 0;
}

static void test_a_session_runs_over_a_stream_through_a_jump_host(void) {
    printf("ProxyJump: a session over a stream through another\n");
    channel_harness jump;
    channel_harness_start(&jump, 1);
    pthread_t jump_thread;
    pthread_create(&jump_thread, NULL, run_thread, &jump.base);

    /* Asked for before the jump host is signed in to: carried once it is. */
    int32_t fd = -1;
    mr_ssh_status status = mr_ssh_session_open_stream(jump.base.session, "127.0.0.1", g_port, &fd);
    CHECK(status == MR_SSH_STATUS_OK && fd >= 0, "open_stream=%d fd=%d", status, fd);

    channel_harness target;
    channel_harness_start_over(&target, 0, fd);
    pthread_t target_thread;
    pthread_create(&target_thread, NULL, run_thread, &target.base);
    channel_write(&target, 0, "echo hop-$((6*7))\n");
    CHECK(wait_channel(&target, 0, "hop-42", 15), "shell through the jump host: %s", target.out[0]);
    CHECK(!jump.opened[0], "the jump host opened a shell");

    /* Nothing listens there: the stream ends, and the session lives on. */
    int32_t refused = -1;
    CHECK(mr_ssh_session_open_stream(jump.base.session, "127.0.0.1", 1, &refused) == MR_SSH_STATUS_OK,
          "open_stream to a closed port");
    CHECK(refused < 0 || stream_reaches_eof(refused, 15), "a refused stream did not end");
    if (refused >= 0) close(refused);
    CHECK(!jump.base.ended, "a refused stream ended the jump host's session");
    CHECK(mr_ssh_session_open_stream(jump.base.session, "", 22, &refused) == MR_SSH_ERROR_INVALID_ARGUMENT,
          "empty host");

    /* The jump host going ends the session that ran through it. */
    mr_ssh_session_request_stop(jump.base.session);
    CHECK(wait_for(&jump.base, NULL, 15), "the jump host did not stop");
    CHECK(wait_for(&target.base, NULL, 15), "the target outlived its jump host");
    CHECK(target.base.last_state == MR_SSH_STATE_FAILED, "target end %u/%u",
          target.base.last_state, target.base.failure);
    CHECK(mr_ssh_session_open_stream(jump.base.session, "127.0.0.1", g_port, &refused) == MR_SSH_ERROR_STOPPED,
          "a stream from an ended session");

    pthread_join(target_thread, NULL);
    pthread_join(jump_thread, NULL);
    CHECK(mr_ssh_session_destroy(target.base.session) == MR_SSH_STATUS_OK, "destroy target");
    CHECK(mr_ssh_session_destroy(jump.base.session) == MR_SSH_STATUS_OK, "destroy jump");
    CHECK(mr_ssh_test_libssh2_blocks() == 0, "libssh2 leaked %ld block(s)", mr_ssh_test_libssh2_blocks());
}

static void test_a_transport_is_closed_by_a_session_never_run(void) {
    printf("ProxyJump: an unused transport is closed\n");
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0, "socketpair");
    channel_harness c;
    channel_harness_start_over(&c, 0, pair[0]);
    CHECK(mr_ssh_session_destroy(c.base.session) == MR_SSH_STATUS_OK, "destroy");
    CHECK(stream_reaches_eof(pair[1], 2), "the transport was left open");
    close(pair[1]);

    mr_ssh_config config = test_config("127.0.0.1", g_port, 5000);
    config.use_transport = 1;
    config.transport_fd = -1;
    mr_ssh_callbacks callbacks = { .on_state = on_state, .on_host_key = on_host_key,
                                   .on_auth_request = on_auth_request, .on_output = on_output };
    mr_ssh_session *session = NULL;
    CHECK(mr_ssh_session_create(&config, &callbacks, NULL, &session) == MR_SSH_ERROR_INVALID_ARGUMENT,
          "a negative transport");
}

static size_t on_output_for_channels_check(void *context, uint32_t id, const uint8_t *bytes, size_t length) {
    (void)context; (void)id; (void)bytes;
    return length;
}

static void test_invalid_arguments_are_refused(void) {
    printf("argument checks\n");
    mr_ssh_session *session = NULL;
    mr_ssh_config config = { .struct_size = sizeof config, .host = "h", .port = 22,
                             .username = "u", .columns = 80, .rows = 24 };
    mr_ssh_callbacks callbacks = { .on_state = on_state, .on_host_key = on_host_key,
                                   .on_auth_request = on_auth_request, .on_output = on_output };
    CHECK(mr_ssh_session_create(NULL, &callbacks, NULL, &session) == MR_SSH_ERROR_INVALID_ARGUMENT, "null config");
    mr_ssh_config no_user = config;
    no_user.username = "";
    CHECK(mr_ssh_session_create(&no_user, &callbacks, NULL, &session) == MR_SSH_ERROR_INVALID_ARGUMENT, "empty user");
    mr_ssh_config zero_rows = config;
    zero_rows.rows = 0;
    CHECK(mr_ssh_session_create(&zero_rows, &callbacks, NULL, &session) == MR_SSH_ERROR_INVALID_ARGUMENT, "rows");
    mr_ssh_callbacks missing = callbacks;
    missing.on_output = NULL;
    CHECK(mr_ssh_session_create(&config, &missing, NULL, &session) == MR_SSH_ERROR_INVALID_ARGUMENT, "callbacks");
    mr_ssh_config proxied = config;
    proxied.proxy_type = MR_SSH_PROXY_SOCKS5;
    proxied.proxy_host = "proxy";
    mr_ssh_config bad = proxied;
    bad.proxy_host = NULL;
    CHECK(mr_ssh_session_create(&bad, &callbacks, NULL, &session) == MR_SSH_ERROR_INVALID_ARGUMENT, "no proxy host");
    bad = proxied;
    bad.proxy_username = "u";
    CHECK(mr_ssh_session_create(&bad, &callbacks, NULL, &session) == MR_SSH_ERROR_INVALID_ARGUMENT, "proxy user, no password");
    bad.proxy_password = "";
    CHECK(mr_ssh_session_create(&bad, &callbacks, NULL, &session) == MR_SSH_ERROR_INVALID_ARGUMENT, "empty proxy password");
    bad = config;
    bad.proxy_username = "u";
    bad.proxy_password = "p";
    CHECK(mr_ssh_session_create(&bad, &callbacks, NULL, &session) == MR_SSH_ERROR_INVALID_ARGUMENT, "sign-in, no proxy");
    bad = proxied;
    bad.proxy_type = 2;
    CHECK(mr_ssh_session_create(&bad, &callbacks, NULL, &session) == MR_SSH_ERROR_INVALID_ARGUMENT, "proxy type");
    bad = config;
    bad.proxy_host = "proxy";
    CHECK(mr_ssh_session_create(&bad, &callbacks, NULL, &session) == MR_SSH_ERROR_INVALID_ARGUMENT, "host, no type");
    char long_host[300];
    memset(long_host, 'a', sizeof long_host - 1);
    long_host[sizeof long_host - 1] = '\0';
    bad = proxied;
    bad.host = long_host;
    CHECK(mr_ssh_session_create(&bad, &callbacks, NULL, &session) == MR_SSH_ERROR_INVALID_ARGUMENT, "256+ byte host");
    CHECK(mr_ssh_session_create(&proxied, &callbacks, NULL, &session) == MR_SSH_STATUS_OK, "valid proxied");
    CHECK(mr_ssh_session_destroy(session) == MR_SSH_STATUS_OK, "destroy proxied");

    CHECK(mr_ssh_session_create(&config, &callbacks, NULL, &session) == MR_SSH_STATUS_OK, "valid");
    CHECK(mr_ssh_session_answer_host_key(session, 1, MR_SSH_HOST_KEY_ACCEPT) == MR_SSH_ERROR_STALE_CHALLENGE, "stale");
    CHECK(mr_ssh_session_resize(session, 0, 10, 0, 0) == MR_SSH_ERROR_INVALID_ARGUMENT, "resize");
    uint8_t *big = calloc(1, MR_SSH_MAX_INPUT_QUEUE_BYTES + 1);
    CHECK(mr_ssh_session_write(session, big, MR_SSH_MAX_INPUT_QUEUE_BYTES + 1) == MR_SSH_ERROR_QUEUE_FULL, "queue");
    free(big);
    mr_ssh_auth_answer nul_password = { .method = MR_SSH_AUTH_PASSWORD,
                                        .secret = (const uint8_t *)"a\0b", .secret_length = 3 };
    CHECK(mr_ssh_session_answer_auth(session, 1, &nul_password) == MR_SSH_ERROR_INVALID_ARGUMENT, "NUL");
    mr_ssh_channel_config shell = { .struct_size = sizeof shell, .kind = MR_SSH_CHANNEL_SHELL,
                                    .columns = 80, .rows = 24 };
    uint32_t channel = 0;
    CHECK(mr_ssh_session_open_channel(session, &shell, &channel) == MR_SSH_ERROR_INVALID_STATE,
          "channels without their callbacks");
    CHECK(mr_ssh_session_destroy(session) == MR_SSH_STATUS_OK, "destroy unstarted");
    mr_ssh_callbacks half = callbacks;
    half.on_channel_output = on_output_for_channels_check;
    CHECK(mr_ssh_session_create(&config, &half, NULL, &session) == MR_SSH_ERROR_INVALID_ARGUMENT,
          "channel output without channel state");
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    g_dir = getenv("MR_SSH_TEST_DIR");
    g_user = getenv("MR_SSH_TEST_USER");
    const char *port = getenv("MR_SSH_TEST_PORT");
    if (!g_dir || !g_user || !port) {
        fprintf(stderr, "run through run_integration.sh\n");
        return 2;
    }
    g_port = (uint16_t)atoi(port);
    /* The tunnel limit test holds a few hundred descriptors: clients, the
     * bridge's tunnels and the echo server's ends. */
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit) == 0 && limit.rlim_cur < 1024) {
        limit.rlim_cur = limit.rlim_max < 1024 ? limit.rlim_max : 1024;
        setrlimit(RLIMIT_NOFILE, &limit);
    }
    CHECK(mr_ssh_bridge_abi_version() == MR_SSH_BRIDGE_ABI_VERSION, "abi");

    test_invalid_arguments_are_refused();
    test_key_signs_in_and_runs_a_command("user_ed25519", NULL);
    test_key_signs_in_and_runs_a_command("user_rsa", NULL);
    test_key_signs_in_and_runs_a_command("user_ecdsa", NULL);
    test_key_signs_in_and_runs_a_command("user_encrypted", "correct horse");
    test_a_rejected_key_is_reported_and_another_tried();
    test_cancelling_the_sign_in_closes_as_cancelled();
    test_a_rejected_host_key_fails_before_sign_in();
    test_a_stop_during_a_challenge_ends_the_run();
    test_a_refused_port_is_reported();
    test_a_hanging_lookup_does_not_delay_a_stop();
    test_a_hanging_lookup_times_out();
    test_a_resize_reaches_the_pty();
    test_refused_output_is_held_not_lost();
    test_a_local_forward_carries_data_both_ways();
    test_concurrent_opens_reach_their_own_destinations();
    test_connections_past_the_limit_wait_their_turn();
    test_a_forward_works_while_output_is_paused();
    test_a_stop_during_a_stalled_paste_is_prompt();
    test_a_proxy_carries_the_connection();
    test_a_proxy_sign_in();
    test_proxy_failures_are_reported();
    test_a_stop_while_the_proxy_is_silent_is_prompt();
    test_shells_share_one_connection();
    test_a_deferred_session_runs_a_command_then_a_shell();
    test_a_refused_command_and_the_channel_limit();
    test_a_session_runs_over_a_stream_through_a_jump_host();
    test_a_transport_is_closed_by_a_session_never_run();

    if (g_failures) {
        fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("all passed\n");
    return 0;
}
