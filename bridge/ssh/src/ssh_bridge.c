#define __STDC_WANT_LIB_EXT1__ 1
#define _DARWIN_C_SOURCE 1

#include "mremote/ssh_bridge.h"
#include "ssh_forward.h"

#include <errno.h>
#include <fcntl.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <libssh2.h>

/* Algorithms, strongest first. Nothing SHA-1 based, no DSA, no CBC: an old
 * server that offers only those fails with MR_SSH_FAILURE_NEGOTIATION rather
 * than being met halfway (docs/ssh-design.md section 6.1). */
static const char kKexPreference[] =
    "mlkem768x25519-sha256,curve25519-sha256,curve25519-sha256@libssh.org,"
    "ecdh-sha2-nistp256,ecdh-sha2-nistp384,ecdh-sha2-nistp521,"
    "diffie-hellman-group-exchange-sha256,diffie-hellman-group16-sha512,"
    "diffie-hellman-group18-sha512,diffie-hellman-group14-sha256";
static const char kHostKeyPreference[] =
    "ssh-ed25519,ecdsa-sha2-nistp256,ecdsa-sha2-nistp384,ecdsa-sha2-nistp521,"
    "rsa-sha2-512,rsa-sha2-256";
static const char kCipherPreference[] =
    "chacha20-poly1305@openssh.com,aes256-gcm@openssh.com,aes128-gcm@openssh.com,"
    "aes256-ctr,aes192-ctr,aes128-ctr";
static const char kMacPreference[] =
    "hmac-sha2-256-etm@openssh.com,hmac-sha2-512-etm@openssh.com,"
    "hmac-sha2-256,hmac-sha2-512";
static const char kSignPreference[] =
    "ssh-ed25519,ecdsa-sha2-nistp256,ecdsa-sha2-nistp384,ecdsa-sha2-nistp521,"
    "rsa-sha2-512,rsa-sha2-256";

#define READ_CHUNK (32u * 1024u)
#define WRITE_CHUNK (32u * 1024u)
#define MAX_AUTH_ATTEMPTS 8u
#define CLOSE_TIMEOUT_MS 1000
/* While closing, how long the socket may take nothing before what is still
 * queued for it is dropped: a server that stopped reading is not waited for. */
#define CLOSE_STALL_MS 250
/* The send queue (see send_callback). Past SEND_QUEUE_HIGH the bulk senders
 * - the shell's input, the forwards - wait for it to drain; the small packets
 * libssh2 sends by itself (window adjustments, replies, keepalives) still go
 * in, up to SEND_QUEUE_LIMIT, past which the connection fails. */
#define SEND_QUEUE_HIGH (64u * 1024u)
#define SEND_QUEUE_LIMIT (1024u * 1024u)

typedef enum {
    CHALLENGE_NONE = 0,
    CHALLENGE_HOST_KEY,
    CHALLENGE_AUTH,
    CHALLENGE_KBD
} challenge_kind;

typedef struct {
    int answered;
    int cancelled;
    mr_ssh_host_key_decision decision;
    mr_ssh_auth_method method;
    uint8_t *secret;
    size_t secret_length;
    uint8_t *passphrase;
    size_t passphrase_length;
    uint8_t **kbd_answers;
    size_t *kbd_lengths;
    size_t kbd_count;
} challenge_answer;

/* One shell or command on the connection (ABI 4). Channel 0 is the first
 * shell. Created by the caller's thread, freed by the run thread once it has
 * reported the channel's end, or by destroy. */
typedef enum {
    PHASE_PENDING = 0,   /* queued; the run thread opens it once signed in */
    PHASE_OPEN,
    PHASE_DONE           /* its end reported; the run thread frees it */
} channel_phase;

typedef struct {
    uint32_t id;
    mr_ssh_channel_kind kind;
    char *command;

    /* Under the session's lock. */
    channel_phase phase;
    int close_requested;
    uint8_t *input;
    size_t input_length;
    size_t input_capacity;
    int resize_pending;
    uint16_t columns, rows, pixel_width, pixel_height;
    int resume_requested;

    /* Run thread only. */
    LIBSSH2_CHANNEL *channel;
    uint8_t *held_output;
    size_t held_length;
    size_t held_offset;
    int paused;
    /* The size of a resize libssh2 has begun to send: once it says EAGAIN it
     * finishes that packet, whatever size the next call asks for. */
    int resize_in_flight;
    uint16_t sent_columns, sent_rows, sent_pw, sent_ph;
    /* Set when this round's write could not go on: the window or the send
     * queue is full. */
    int want_write;
    int resize_blocked;
} term_channel;

struct mr_ssh_session {
    pthread_mutex_t lock;
    pthread_cond_t cond;

    char *host;
    uint16_t port;
    char *username;
    char *term;
    mr_ssh_forward *forwards;
    size_t forward_count;
    /* ABI 3. NULL for a direct connection. */
    char *proxy_host;
    char *proxy_username;   /* RFC 1929, or NULL */
    char *proxy_password;
    uint16_t proxy_port;
    uint32_t keepalive_seconds;
    uint32_t connect_timeout_ms;
    mr_ssh_callbacks callbacks;
    void *context;

    int wake_pipe[2];

    /* Under lock. */
    int stop_requested;
    int run_started;
    int running;
    pthread_t run_thread;
    uint64_t next_challenge_id;
    uint64_t pending_challenge_id;
    challenge_kind pending_kind;
    size_t pending_kbd_count;
    challenge_answer answer;
    /* ABI 4. Open, pending and ending channels; slots past channel_count are
     * NULL. The slot array changes under the lock, by the caller's thread
     * (open) and the run thread (free). */
    term_channel *channels[MR_SSH_MAX_CHANNELS];
    size_t channel_count;
    uint32_t next_channel_id;
    /* ABI 5. Streams the run thread has yet to hand its forwarder: the
     * session's end of each pair, and where it goes. */
    struct {
        int fd;
        char *host;
        uint16_t port;
    } pending_streams[MR_SSH_MAX_PENDING_STREAMS];
    size_t pending_stream_count;
    /* The run thread has left its loop: no stream will be carried. */
    int streams_closed;

    /* Run thread only; but for a transport (ABI 5), set by create. */
    int socket_fd;
    int has_transport;
    LIBSSH2_SESSION *ssh;
    /* A shell has been asked for: the session ends with its last shell. */
    int had_shell;
    int kbd_cancelled;
    /* The keyboard-interactive call's deadline, restarted after each round
     * the user answers: their think time does not count against it. */
    int64_t kbd_deadline;
    /* What libssh2 has sent that the socket has not taken yet. */
    uint8_t *send_queue;
    size_t send_offset, send_length, send_capacity;
    /* A send to the socket failed (errno), or the connection is being torn
     * down (EPIPE): every later libssh2 send fails at once. */
    int send_error;
    /* The socket gave libssh2 bytes since the run loop last cleared this. */
    int received;
};

static pthread_once_t g_libssh2_once = PTHREAD_ONCE_INIT;
static int g_libssh2_ready;

static void libssh2_global_init(void) {
    g_libssh2_ready = libssh2_init(0) == 0;
}

uint32_t mr_ssh_bridge_abi_version(void) { return MR_SSH_BRIDGE_ABI_VERSION; }

/* ---- small helpers ---------------------------------------------------- */

static void wipe(void *bytes, size_t length) {
    if (bytes && length) memset_s(bytes, length, 0, length);
}

static void wipe_free(void *bytes, size_t length) {
    wipe(bytes, length);
    free(bytes);
}

/* libssh2's allocator: what it frees is wiped first. Keyboard-interactive
 * answers are handed to it to free, and its packet buffers hold passwords.
 * Each block keeps its size in a header that preserves malloc's alignment. */
#define ALLOC_HEADER 16u

#ifdef MR_SSH_TEST_HOOKS
/* Tests only: libssh2's blocks not yet freed, across all sessions - 0 once
 * every session is destroyed, or libssh2 leaked. */
static long g_test_blocks;
long mr_ssh_test_libssh2_blocks(void);
long mr_ssh_test_libssh2_blocks(void) { return __atomic_load_n(&g_test_blocks, __ATOMIC_SEQ_CST); }
#define TEST_COUNT_BLOCK(delta) __atomic_add_fetch(&g_test_blocks, (delta), __ATOMIC_SEQ_CST)
#else
#define TEST_COUNT_BLOCK(delta) ((void)0)
#endif

static LIBSSH2_ALLOC_FUNC(wiping_alloc) {
    (void)abstract;
    if (count > SIZE_MAX - ALLOC_HEADER) return NULL;
    uint8_t *block = malloc(ALLOC_HEADER + count);
    if (!block) return NULL;
    TEST_COUNT_BLOCK(1);
    memcpy(block, &count, sizeof count);
    return block + ALLOC_HEADER;
}

static LIBSSH2_FREE_FUNC(wiping_free) {
    (void)abstract;
    if (!ptr) return;
    TEST_COUNT_BLOCK(-1);
    uint8_t *block = (uint8_t *)ptr - ALLOC_HEADER;
    size_t count;
    memcpy(&count, block, sizeof count);
    wipe_free(block, ALLOC_HEADER + count);
}

static LIBSSH2_REALLOC_FUNC(wiping_realloc) {
    if (!ptr) return wiping_alloc(count, abstract);
    size_t old;
    memcpy(&old, (uint8_t *)ptr - ALLOC_HEADER, sizeof old);
    void *grown = wiping_alloc(count, abstract);
    if (!grown) return NULL;
    memcpy(grown, ptr, old < count ? old : count);
    wiping_free(ptr, abstract);
    return grown;
}

static char *copy_string(const char *source, size_t limit) {
    if (!source) return NULL;
    size_t length = strnlen(source, limit + 1);
    if (length == 0 || length > limit) return NULL;
    char *copy = malloc(length + 1);
    if (copy) memcpy(copy, source, length + 1);
    return copy;
}

static uint8_t *copy_bytes(const uint8_t *source, size_t length) {
    uint8_t *copy = malloc(length ? length : 1);
    if (copy && length) memcpy(copy, source, length);
    return copy;
}

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void wake(mr_ssh_session *s) {
    const char byte = 1;
    ssize_t ignored = write(s->wake_pipe[1], &byte, 1);
    (void)ignored;
}

static void drain_wake_pipe(mr_ssh_session *s) {
    char buffer[64];
    while (read(s->wake_pipe[0], buffer, sizeof buffer) > 0) {}
}

static int stop_requested(mr_ssh_session *s) {
    pthread_mutex_lock(&s->lock);
    int stop = s->stop_requested;
    pthread_mutex_unlock(&s->lock);
    return stop;
}

static void clear_answer(challenge_answer *answer) {
    wipe_free(answer->secret, answer->secret_length);
    wipe_free(answer->passphrase, answer->passphrase_length);
    if (answer->kbd_answers) {
        for (size_t i = 0; i < answer->kbd_count; i++) {
            wipe_free(answer->kbd_answers[i], answer->kbd_lengths[i]);
        }
    }
    free(answer->kbd_answers);
    free(answer->kbd_lengths);
    memset(answer, 0, sizeof *answer);
}

static void report_state(mr_ssh_session *s, mr_ssh_state state, mr_ssh_failure failure, int32_t detail) {
    if (s->callbacks.on_state) s->callbacks.on_state(s->context, state, failure, detail);
}

/* ---- challenges --------------------------------------------------------- */

static uint64_t open_challenge(mr_ssh_session *s, challenge_kind kind, size_t kbd_count) {
    pthread_mutex_lock(&s->lock);
    clear_answer(&s->answer);
    uint64_t id = ++s->next_challenge_id;
    s->pending_challenge_id = id;
    s->pending_kind = kind;
    s->pending_kbd_count = kbd_count;
    pthread_mutex_unlock(&s->lock);
    return id;
}

/* Waits for the answer to the open challenge. Returns 0 with the answer moved
 * into *out, or -1 when stopped or timed out (the challenge is closed either
 * way, so a late answer is stale). */
static int await_challenge(mr_ssh_session *s, challenge_answer *out) {
    struct timespec deadline;
    struct timeval tv;
    gettimeofday(&tv, NULL);
    deadline.tv_sec = tv.tv_sec + MR_SSH_CHALLENGE_TIMEOUT_MS / 1000;
    deadline.tv_nsec = (long)tv.tv_usec * 1000;

    pthread_mutex_lock(&s->lock);
    int result = 0;
    while (!s->answer.answered && !s->stop_requested) {
        if (pthread_cond_timedwait(&s->cond, &s->lock, &deadline) == ETIMEDOUT) {
            result = -1;
            break;
        }
    }
    if (s->stop_requested) result = -1;
    if (result == 0) {
        *out = s->answer;
        memset(&s->answer, 0, sizeof s->answer);
    } else {
        clear_answer(&s->answer);
    }
    s->pending_challenge_id = 0;
    s->pending_kind = CHALLENGE_NONE;
    pthread_mutex_unlock(&s->lock);
    return result;
}

/* Under lock: the answer slot for challenge_id, or NULL when it is stale. */
static challenge_answer *answer_slot(mr_ssh_session *s, uint64_t challenge_id, challenge_kind kind) {
    if (challenge_id == 0 || challenge_id != s->pending_challenge_id) return NULL;
    if (kind != CHALLENGE_NONE && s->pending_kind != kind) return NULL;
    if (s->answer.answered) return NULL;
    return &s->answer;
}

mr_ssh_status mr_ssh_session_answer_host_key(
    mr_ssh_session *s, uint64_t challenge_id, mr_ssh_host_key_decision decision) {
    if (!s || (decision != MR_SSH_HOST_KEY_ACCEPT && decision != MR_SSH_HOST_KEY_REJECT)) {
        return MR_SSH_ERROR_INVALID_ARGUMENT;
    }
    pthread_mutex_lock(&s->lock);
    challenge_answer *slot = answer_slot(s, challenge_id, CHALLENGE_HOST_KEY);
    if (!slot) {
        pthread_mutex_unlock(&s->lock);
        return MR_SSH_ERROR_STALE_CHALLENGE;
    }
    slot->decision = decision;
    slot->answered = 1;
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->lock);
    return MR_SSH_STATUS_OK;
}

mr_ssh_status mr_ssh_session_answer_auth(
    mr_ssh_session *s, uint64_t challenge_id, const mr_ssh_auth_answer *answer) {
    if (!s || !answer) return MR_SSH_ERROR_INVALID_ARGUMENT;
    switch (answer->method) {
    case 0:
        break;
    case MR_SSH_AUTH_PASSWORD:
    case MR_SSH_AUTH_PUBLICKEY:
        if (!answer->secret || answer->secret_length == 0 ||
            answer->secret_length > MR_SSH_MAX_SECRET_BYTES) {
            return MR_SSH_ERROR_INVALID_ARGUMENT;
        }
        if (answer->passphrase_length > MR_SSH_MAX_PASSPHRASE_BYTES ||
            (answer->passphrase_length && !answer->passphrase)) {
            return MR_SSH_ERROR_INVALID_ARGUMENT;
        }
        break;
    case MR_SSH_AUTH_KEYBOARD_INTERACTIVE:
        break;
    default:
        return MR_SSH_ERROR_INVALID_ARGUMENT;
    }
    /* A password must not carry NULs: libssh2 takes it with a length, but a
     * server that reads it as a C string would see a different password. */
    if (answer->method == MR_SSH_AUTH_PASSWORD &&
        memchr(answer->secret, 0, answer->secret_length)) {
        return MR_SSH_ERROR_INVALID_ARGUMENT;
    }

    uint8_t *secret = NULL, *passphrase = NULL;
    if (answer->secret_length && answer->method != MR_SSH_AUTH_KEYBOARD_INTERACTIVE && answer->method) {
        secret = copy_bytes(answer->secret, answer->secret_length);
        if (!secret) return MR_SSH_ERROR_OUT_OF_MEMORY;
    }
    if (answer->method == MR_SSH_AUTH_PUBLICKEY && answer->passphrase_length) {
        /* NUL-terminated: libssh2 takes the passphrase as a C string. */
        passphrase = malloc(answer->passphrase_length + 1);
        if (!passphrase) {
            wipe_free(secret, answer->secret_length);
            return MR_SSH_ERROR_OUT_OF_MEMORY;
        }
        memcpy(passphrase, answer->passphrase, answer->passphrase_length);
        passphrase[answer->passphrase_length] = 0;
    }

    pthread_mutex_lock(&s->lock);
    challenge_answer *slot = answer_slot(s, challenge_id, CHALLENGE_AUTH);
    if (!slot) {
        pthread_mutex_unlock(&s->lock);
        wipe_free(secret, answer->secret_length);
        wipe_free(passphrase, answer->passphrase_length + 1);
        return MR_SSH_ERROR_STALE_CHALLENGE;
    }
    slot->method = answer->method;
    slot->cancelled = answer->method == 0;
    slot->secret = secret;
    slot->secret_length = secret ? answer->secret_length : 0;
    slot->passphrase = passphrase;
    slot->passphrase_length = passphrase ? answer->passphrase_length + 1 : 0;
    slot->answered = 1;
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->lock);
    return MR_SSH_STATUS_OK;
}

mr_ssh_status mr_ssh_session_answer_keyboard_interactive(
    mr_ssh_session *s, uint64_t challenge_id,
    const uint8_t *const *answers, const size_t *lengths, size_t count) {
    if (!s || count > MR_SSH_MAX_KBD_PROMPTS || (count && (!answers || !lengths))) {
        return MR_SSH_ERROR_INVALID_ARGUMENT;
    }
    for (size_t i = 0; i < count; i++) {
        if (lengths[i] > MR_SSH_MAX_KBD_ANSWER_BYTES || (lengths[i] && !answers[i])) {
            return MR_SSH_ERROR_INVALID_ARGUMENT;
        }
    }
    uint8_t **copies = count ? calloc(count, sizeof *copies) : NULL;
    size_t *copied_lengths = count ? calloc(count, sizeof *copied_lengths) : NULL;
    if (count && (!copies || !copied_lengths)) {
        free(copies);
        free(copied_lengths);
        return MR_SSH_ERROR_OUT_OF_MEMORY;
    }
    for (size_t i = 0; i < count; i++) {
        copies[i] = copy_bytes(answers[i], lengths[i]);
        copied_lengths[i] = lengths[i];
        if (!copies[i]) {
            for (size_t j = 0; j < i; j++) wipe_free(copies[j], copied_lengths[j]);
            free(copies);
            free(copied_lengths);
            return MR_SSH_ERROR_OUT_OF_MEMORY;
        }
    }

    pthread_mutex_lock(&s->lock);
    challenge_answer *slot = answer_slot(s, challenge_id, CHALLENGE_KBD);
    if (!slot || count != s->pending_kbd_count) {
        mr_ssh_status status = slot ? MR_SSH_ERROR_INVALID_ARGUMENT : MR_SSH_ERROR_STALE_CHALLENGE;
        pthread_mutex_unlock(&s->lock);
        for (size_t i = 0; i < count; i++) wipe_free(copies[i], copied_lengths[i]);
        free(copies);
        free(copied_lengths);
        return status;
    }
    slot->kbd_answers = copies;
    slot->kbd_lengths = copied_lengths;
    slot->kbd_count = count;
    slot->answered = 1;
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->lock);
    return MR_SSH_STATUS_OK;
}

mr_ssh_status mr_ssh_session_cancel_challenge(mr_ssh_session *s, uint64_t challenge_id) {
    if (!s) return MR_SSH_ERROR_INVALID_ARGUMENT;
    pthread_mutex_lock(&s->lock);
    challenge_answer *slot = answer_slot(s, challenge_id, CHALLENGE_NONE);
    if (!slot) {
        pthread_mutex_unlock(&s->lock);
        return MR_SSH_ERROR_STALE_CHALLENGE;
    }
    slot->cancelled = 1;
    slot->decision = MR_SSH_HOST_KEY_REJECT;
    slot->method = 0;
    slot->answered = 1;
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->lock);
    return MR_SSH_STATUS_OK;
}

/* ---- thread-safe controls ---------------------------------------------- */

/* Under the lock. A channel that has ended is gone for the caller. */
static term_channel *find_channel(mr_ssh_session *s, uint32_t id) {
    for (size_t i = 0; i < s->channel_count; i++) {
        term_channel *c = s->channels[i];
        if (c->id == id && c->phase != PHASE_DONE) return c;
    }
    return NULL;
}

static int valid_size(uint16_t columns, uint16_t rows) {
    return columns >= MR_SSH_MIN_TERMINAL_DIMENSION && rows >= MR_SSH_MIN_TERMINAL_DIMENSION &&
           columns <= MR_SSH_MAX_TERMINAL_DIMENSION && rows <= MR_SSH_MAX_TERMINAL_DIMENSION;
}

static term_channel *channel_new(uint32_t id, mr_ssh_channel_kind kind, const char *command,
                                 uint16_t columns, uint16_t rows, uint16_t pw, uint16_t ph) {
    term_channel *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->id = id;
    c->kind = kind;
    if (command) {
        c->command = copy_string(command, MR_SSH_MAX_COMMAND_BYTES);
        if (!c->command) {
            free(c);
            return NULL;
        }
    }
    c->columns = columns;
    c->rows = rows;
    c->pixel_width = pw;
    c->pixel_height = ph;
    return c;
}

/* Its libssh2 channel is freed by then. */
static void channel_free(term_channel *c) {
    if (!c) return;
    wipe_free(c->input, c->input_capacity);
    if (c->held_output) wipe_free(c->held_output, READ_CHUNK);
    free(c->command);
    free(c);
}

static mr_ssh_status channel_write(mr_ssh_session *s, uint32_t id, const uint8_t *bytes, size_t length) {
    if (!s || (length && !bytes)) return MR_SSH_ERROR_INVALID_ARGUMENT;
    if (length == 0) return MR_SSH_STATUS_OK;
    pthread_mutex_lock(&s->lock);
    if (s->stop_requested) {
        pthread_mutex_unlock(&s->lock);
        return MR_SSH_ERROR_STOPPED;
    }
    term_channel *c = find_channel(s, id);
    if (!c || c->close_requested) {
        pthread_mutex_unlock(&s->lock);
        return id == 0 ? MR_SSH_ERROR_STOPPED : MR_SSH_ERROR_INVALID_ARGUMENT;
    }
    if (length > MR_SSH_MAX_INPUT_QUEUE_BYTES - c->input_length) {
        pthread_mutex_unlock(&s->lock);
        return MR_SSH_ERROR_QUEUE_FULL;
    }
    size_t needed = c->input_length + length;
    if (needed > c->input_capacity) {
        size_t capacity = c->input_capacity ? c->input_capacity : 4096;
        while (capacity < needed) capacity *= 2;
        if (capacity > MR_SSH_MAX_INPUT_QUEUE_BYTES) capacity = MR_SSH_MAX_INPUT_QUEUE_BYTES;
        uint8_t *grown = malloc(capacity);
        if (!grown) {
            pthread_mutex_unlock(&s->lock);
            return MR_SSH_ERROR_OUT_OF_MEMORY;
        }
        /* Not realloc: the old buffer held keystrokes, and is wiped. */
        if (c->input_length) memcpy(grown, c->input, c->input_length);
        wipe_free(c->input, c->input_capacity);
        c->input = grown;
        c->input_capacity = capacity;
    }
    memcpy(c->input + c->input_length, bytes, length);
    c->input_length += length;
    pthread_mutex_unlock(&s->lock);
    wake(s);
    return MR_SSH_STATUS_OK;
}

static mr_ssh_status channel_resize(mr_ssh_session *s, uint32_t id, uint16_t columns, uint16_t rows,
                                    uint16_t pixel_width, uint16_t pixel_height) {
    if (!s || !valid_size(columns, rows)) return MR_SSH_ERROR_INVALID_ARGUMENT;
    pthread_mutex_lock(&s->lock);
    term_channel *c = find_channel(s, id);
    if (!c) {
        pthread_mutex_unlock(&s->lock);
        /* The first shell's size is kept for a session that has none yet. */
        return id == 0 ? MR_SSH_STATUS_OK : MR_SSH_ERROR_INVALID_ARGUMENT;
    }
    c->columns = columns;
    c->rows = rows;
    c->pixel_width = pixel_width;
    c->pixel_height = pixel_height;
    c->resize_pending = 1;
    pthread_mutex_unlock(&s->lock);
    wake(s);
    return MR_SSH_STATUS_OK;
}

static mr_ssh_status channel_resume(mr_ssh_session *s, uint32_t id) {
    if (!s) return MR_SSH_ERROR_INVALID_ARGUMENT;
    pthread_mutex_lock(&s->lock);
    term_channel *c = find_channel(s, id);
    if (c) c->resume_requested = 1;
    pthread_mutex_unlock(&s->lock);
    if (!c) return id == 0 ? MR_SSH_STATUS_OK : MR_SSH_ERROR_INVALID_ARGUMENT;
    wake(s);
    return MR_SSH_STATUS_OK;
}

mr_ssh_status mr_ssh_session_write(mr_ssh_session *s, const uint8_t *bytes, size_t length) {
    return channel_write(s, 0, bytes, length);
}

mr_ssh_status mr_ssh_session_resize(
    mr_ssh_session *s, uint16_t columns, uint16_t rows, uint16_t pixel_width, uint16_t pixel_height) {
    return channel_resize(s, 0, columns, rows, pixel_width, pixel_height);
}

mr_ssh_status mr_ssh_session_resume_output(mr_ssh_session *s) { return channel_resume(s, 0); }

mr_ssh_status mr_ssh_channel_write(mr_ssh_session *s, uint32_t id, const uint8_t *bytes, size_t length) {
    return channel_write(s, id, bytes, length);
}

mr_ssh_status mr_ssh_channel_resize(mr_ssh_session *s, uint32_t id, uint16_t columns, uint16_t rows,
                                    uint16_t pixel_width, uint16_t pixel_height) {
    return channel_resize(s, id, columns, rows, pixel_width, pixel_height);
}

mr_ssh_status mr_ssh_channel_resume_output(mr_ssh_session *s, uint32_t id) { return channel_resume(s, id); }

mr_ssh_status mr_ssh_channel_close(mr_ssh_session *s, uint32_t id) {
    if (!s) return MR_SSH_ERROR_INVALID_ARGUMENT;
    pthread_mutex_lock(&s->lock);
    term_channel *c = find_channel(s, id);
    if (c) c->close_requested = 1;
    pthread_mutex_unlock(&s->lock);
    if (!c) return MR_SSH_ERROR_INVALID_ARGUMENT;
    wake(s);
    return MR_SSH_STATUS_OK;
}

mr_ssh_status mr_ssh_session_open_channel(
    mr_ssh_session *s, const mr_ssh_channel_config *config, uint32_t *out_id) {
    if (out_id) *out_id = 0;
    if (!s || !config || !out_id || config->struct_size < sizeof(mr_ssh_channel_config)) {
        return MR_SSH_ERROR_INVALID_ARGUMENT;
    }
    if (!s->callbacks.on_channel_output || !s->callbacks.on_channel_state) return MR_SSH_ERROR_INVALID_STATE;
    if (config->kind == MR_SSH_CHANNEL_SHELL) {
        if (config->command || !valid_size(config->columns, config->rows)) return MR_SSH_ERROR_INVALID_ARGUMENT;
    } else if (config->kind == MR_SSH_CHANNEL_EXEC) {
        if (!config->command || strnlen(config->command, MR_SSH_MAX_COMMAND_BYTES + 1) == 0 ||
            strnlen(config->command, MR_SSH_MAX_COMMAND_BYTES + 1) > MR_SSH_MAX_COMMAND_BYTES) {
            return MR_SSH_ERROR_INVALID_ARGUMENT;
        }
    } else {
        return MR_SSH_ERROR_INVALID_ARGUMENT;
    }
    pthread_mutex_lock(&s->lock);
    if (s->stop_requested) {
        pthread_mutex_unlock(&s->lock);
        return MR_SSH_ERROR_STOPPED;
    }
    if (s->channel_count >= MR_SSH_MAX_CHANNELS) {
        pthread_mutex_unlock(&s->lock);
        return MR_SSH_ERROR_QUEUE_FULL;
    }
    uint32_t id = ++s->next_channel_id;
    term_channel *c = channel_new(id, config->kind, config->command, config->columns, config->rows,
                                  config->pixel_width, config->pixel_height);
    if (!c) {
        pthread_mutex_unlock(&s->lock);
        return MR_SSH_ERROR_OUT_OF_MEMORY;
    }
    s->channels[s->channel_count++] = c;
    pthread_mutex_unlock(&s->lock);
    *out_id = id;
    wake(s);
    return MR_SSH_STATUS_OK;
}

mr_ssh_status mr_ssh_session_open_stream(mr_ssh_session *s, const char *host, uint16_t port, int32_t *out_fd) {
    if (out_fd) *out_fd = -1;
    if (!s || !host || !out_fd || port == 0 || strnlen(host, MR_SSH_MAX_HOST_BYTES + 1) == 0 ||
        strnlen(host, MR_SSH_MAX_HOST_BYTES + 1) > MR_SSH_MAX_HOST_BYTES) {
        return MR_SSH_ERROR_INVALID_ARGUMENT;
    }
    char *copy = strdup(host);
    if (!copy) return MR_SSH_ERROR_OUT_OF_MEMORY;
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) {
        free(copy);
        return MR_SSH_ERROR_OUT_OF_MEMORY;
    }
    int one = 1;
    setsockopt(pair[0], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    setsockopt(pair[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    pthread_mutex_lock(&s->lock);
    mr_ssh_status status = MR_SSH_STATUS_OK;
    if (s->stop_requested || s->streams_closed) {
        status = MR_SSH_ERROR_STOPPED;
    } else if (s->pending_stream_count >= MR_SSH_MAX_PENDING_STREAMS) {
        status = MR_SSH_ERROR_QUEUE_FULL;
    } else {
        size_t i = s->pending_stream_count++;
        s->pending_streams[i].fd = pair[1];
        s->pending_streams[i].host = copy;
        s->pending_streams[i].port = port;
    }
    pthread_mutex_unlock(&s->lock);
    if (status != MR_SSH_STATUS_OK) {
        close(pair[0]);
        close(pair[1]);
        free(copy);
        return status;
    }
    *out_fd = pair[0];
    wake(s);
    return MR_SSH_STATUS_OK;
}

/* Under the lock, or with the run thread gone: the streams no one will
 * carry, closed so their callers read EOF. */
static void close_pending_streams(mr_ssh_session *s) {
    for (size_t i = 0; i < s->pending_stream_count; i++) {
        close(s->pending_streams[i].fd);
        free(s->pending_streams[i].host);
    }
    s->pending_stream_count = 0;
}

mr_ssh_status mr_ssh_session_request_stop(mr_ssh_session *s) {
    if (!s) return MR_SSH_ERROR_INVALID_ARGUMENT;
    pthread_mutex_lock(&s->lock);
    s->stop_requested = 1;
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->lock);
    wake(s);
    return MR_SSH_STATUS_OK;
}

/* ---- create / destroy ---------------------------------------------------- */

static int set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    return flags < 0 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

/* The strings create copied, and the channels. */
static void free_copies(mr_ssh_session *s) {
    for (size_t i = 0; i < s->channel_count; i++) channel_free(s->channels[i]);
    s->channel_count = 0;
    for (size_t i = 0; i < s->forward_count; i++) free((char *)s->forwards[i].remote_host);
    free(s->forwards);
    free(s->proxy_host);
    if (s->proxy_username) wipe_free(s->proxy_username, strlen(s->proxy_username));
    if (s->proxy_password) wipe_free(s->proxy_password, strlen(s->proxy_password));
    free(s->host);
    free(s->username);
    free(s->term);
}

mr_ssh_status mr_ssh_session_create(
    const mr_ssh_config *config, const mr_ssh_callbacks *callbacks, void *context,
    mr_ssh_session **out_session) {
    if (!out_session) return MR_SSH_ERROR_INVALID_ARGUMENT;
    *out_session = NULL;
    if (!config || !callbacks || config->struct_size < sizeof(mr_ssh_config)) {
        return MR_SSH_ERROR_INVALID_ARGUMENT;
    }
    if (!callbacks->on_state || !callbacks->on_host_key || !callbacks->on_auth_request ||
        !(callbacks->on_output || callbacks->on_channel_output)) {
        return MR_SSH_ERROR_INVALID_ARGUMENT;
    }
    /* Both or neither. */
    if (!callbacks->on_channel_output != !callbacks->on_channel_state) return MR_SSH_ERROR_INVALID_ARGUMENT;
    if (config->forward_count > MR_SSH_MAX_FORWARDS || (config->forward_count && !config->forwards)) {
        return MR_SSH_ERROR_INVALID_ARGUMENT;
    }
    for (size_t i = 0; i < config->forward_count; i++) {
        const mr_ssh_forward *f = &config->forwards[i];
        if (f->local_port == 0 || f->remote_port == 0 || !f->remote_host ||
            strnlen(f->remote_host, MR_SSH_MAX_HOST_BYTES + 1) == 0 ||
            strnlen(f->remote_host, MR_SSH_MAX_HOST_BYTES + 1) > MR_SSH_MAX_HOST_BYTES) {
            return MR_SSH_ERROR_INVALID_ARGUMENT;
        }
    }
    /* RFC 1929: both or neither, 1-255 bytes each, only with a proxy. */
    if ((config->proxy_username != NULL) != (config->proxy_password != NULL)) return MR_SSH_ERROR_INVALID_ARGUMENT;
    if (config->proxy_username) {
        size_t user = strnlen(config->proxy_username, 256), password = strnlen(config->proxy_password, 256);
        if (config->proxy_type != MR_SSH_PROXY_SOCKS5 || user == 0 || user > 255 || password == 0 || password > 255) {
            return MR_SSH_ERROR_INVALID_ARGUMENT;
        }
    }
    if (config->use_transport && (config->transport_fd < 0 || config->proxy_type != MR_SSH_PROXY_NONE)) {
        return MR_SSH_ERROR_INVALID_ARGUMENT;
    }
    if (config->proxy_type == MR_SSH_PROXY_NONE) {
        if (config->proxy_host || config->proxy_port) return MR_SSH_ERROR_INVALID_ARGUMENT;
    } else if (config->proxy_type == MR_SSH_PROXY_SOCKS5) {
        /* The host goes to the proxy as a SOCKS5 domain name. */
        if (!config->proxy_host || strnlen(config->proxy_host, MR_SSH_MAX_HOST_BYTES + 1) == 0 ||
            strnlen(config->proxy_host, MR_SSH_MAX_HOST_BYTES + 1) > MR_SSH_MAX_HOST_BYTES ||
            !config->host ||
            strnlen(config->host, MR_SSH_MAX_PROXY_HOST_BYTES + 1) > MR_SSH_MAX_PROXY_HOST_BYTES) {
            return MR_SSH_ERROR_INVALID_ARGUMENT;
        }
    } else {
        return MR_SSH_ERROR_INVALID_ARGUMENT;
    }
    if (config->port == 0 ||
        config->columns < MR_SSH_MIN_TERMINAL_DIMENSION || config->rows < MR_SSH_MIN_TERMINAL_DIMENSION ||
        config->columns > MR_SSH_MAX_TERMINAL_DIMENSION || config->rows > MR_SSH_MAX_TERMINAL_DIMENSION) {
        return MR_SSH_ERROR_INVALID_ARGUMENT;
    }
    pthread_once(&g_libssh2_once, libssh2_global_init);
    if (!g_libssh2_ready) return MR_SSH_ERROR_INVALID_STATE;

    mr_ssh_session *s = calloc(1, sizeof *s);
    if (!s) return MR_SSH_ERROR_OUT_OF_MEMORY;
    s->socket_fd = -1;
    s->wake_pipe[0] = s->wake_pipe[1] = -1;
    s->host = copy_string(config->host, MR_SSH_MAX_HOST_BYTES);
    s->username = copy_string(config->username, MR_SSH_MAX_USERNAME_BYTES);
    s->term = copy_string(config->term ? config->term : "xterm-256color", MR_SSH_MAX_TERM_BYTES);
    if (!s->host || !s->username || !s->term) {
        free_copies(s);
        free(s);
        return MR_SSH_ERROR_INVALID_ARGUMENT;
    }
    if (config->proxy_type == MR_SSH_PROXY_SOCKS5) {
        s->proxy_host = copy_string(config->proxy_host, MR_SSH_MAX_HOST_BYTES);
        if (!s->proxy_host) {
            free_copies(s);
            free(s);
            return MR_SSH_ERROR_OUT_OF_MEMORY;
        }
        s->proxy_port = config->proxy_port ? config->proxy_port : 1080;
        if (config->proxy_username) {
            s->proxy_username = strdup(config->proxy_username);
            s->proxy_password = strdup(config->proxy_password);
            if (!s->proxy_username || !s->proxy_password) {
                free_copies(s);
                free(s);
                return MR_SSH_ERROR_OUT_OF_MEMORY;
            }
        }
    }
    s->port = config->port;
    if (!config->defer_shell) {
        s->channels[0] = channel_new(0, MR_SSH_CHANNEL_SHELL, NULL, config->columns, config->rows,
                                     config->pixel_width, config->pixel_height);
        if (!s->channels[0]) {
            free_copies(s);
            free(s);
            return MR_SSH_ERROR_OUT_OF_MEMORY;
        }
        s->channel_count = 1;
    }
    s->keepalive_seconds = config->keepalive_seconds;
    s->connect_timeout_ms = config->connect_timeout_ms ? config->connect_timeout_ms
                                                       : MR_SSH_DEFAULT_CONNECT_TIMEOUT_MS;
    s->callbacks = *callbacks;
    s->context = context;
    if (config->forward_count) {
        s->forwards = calloc(config->forward_count, sizeof *s->forwards);
        if (!s->forwards) {
            free_copies(s);
            free(s);
            return MR_SSH_ERROR_OUT_OF_MEMORY;
        }
        s->forward_count = config->forward_count;
        for (size_t i = 0; i < config->forward_count; i++) {
            s->forwards[i] = config->forwards[i];
            /* Checked above, so NULL here means out of memory. */
            s->forwards[i].remote_host = copy_string(config->forwards[i].remote_host, MR_SSH_MAX_HOST_BYTES);
            if (!s->forwards[i].remote_host) {
                free_copies(s);
                free(s);
                return MR_SSH_ERROR_OUT_OF_MEMORY;
            }
        }
    }

    if (pipe(s->wake_pipe) != 0 || set_nonblocking(s->wake_pipe[0]) != 0 ||
        set_nonblocking(s->wake_pipe[1]) != 0) {
        if (s->wake_pipe[0] >= 0) close(s->wake_pipe[0]);
        if (s->wake_pipe[1] >= 0) close(s->wake_pipe[1]);
        free_copies(s);
        free(s);
        return MR_SSH_ERROR_OUT_OF_MEMORY;
    }
    pthread_mutex_init(&s->lock, NULL);
    pthread_cond_init(&s->cond, NULL);
    if (config->use_transport) {
        int one = 1;
        setsockopt(config->transport_fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
        set_nonblocking(config->transport_fd);
        s->socket_fd = config->transport_fd;
        s->has_transport = 1;
    }
    *out_session = s;
    return MR_SSH_STATUS_OK;
}

mr_ssh_status mr_ssh_session_destroy(mr_ssh_session *s) {
    if (!s) return MR_SSH_ERROR_INVALID_ARGUMENT;
    pthread_mutex_lock(&s->lock);
    if (s->running && pthread_equal(s->run_thread, pthread_self())) {
        pthread_mutex_unlock(&s->lock);
        return MR_SSH_ERROR_INVALID_STATE;
    }
    s->stop_requested = 1;
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->lock);
    wake(s);

    pthread_mutex_lock(&s->lock);
    while (s->running) pthread_cond_wait(&s->cond, &s->lock);
    clear_answer(&s->answer);
    pthread_mutex_unlock(&s->lock);

    close(s->wake_pipe[0]);
    close(s->wake_pipe[1]);
    /* A transport the session never ran on. */
    if (s->socket_fd >= 0) close(s->socket_fd);
    close_pending_streams(s);
    pthread_mutex_destroy(&s->lock);
    pthread_cond_destroy(&s->cond);
    free_copies(s);
    free(s);
    return MR_SSH_STATUS_OK;
}

/* ---- the run thread: I/O ------------------------------------------------- */

/* Sends what is queued, as far as the socket takes it. */
static void flush_send_queue(mr_ssh_session *s) {
    while (s->send_offset < s->send_length && !s->send_error) {
        ssize_t n = send(s->socket_fd, s->send_queue + s->send_offset,
                         s->send_length - s->send_offset, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) s->send_error = errno;
            return;
        }
        s->send_offset += (size_t)n;
    }
    if (s->send_offset == s->send_length) s->send_offset = s->send_length = 0;
}

/* Whether the bulk senders should wait for the queue to drain. */
static int send_congested(mr_ssh_session *s) {
    return s->send_length - s->send_offset >= SEND_QUEUE_HIGH;
}

static int congested_callback(void *context) { return send_congested(context); }

/* libssh2's send. It always takes the whole packet: what the socket does not
 * take at once is queued here, and wait_io sends it on.
 *
 * libssh2 cannot drop a packet it has partly sent: until the same call is
 * repeated, it refuses every other packet with EAGAIN, before it even tries
 * the socket - including the CHANNEL_EOF and CHANNEL_CLOSE that
 * libssh2_channel_free and libssh2_session_free send. A stop with a packet
 * half out (a paste into a full socket) would then leave those frees saying
 * EAGAIN for ever, leaking the session. With this, libssh2 never has a packet
 * in flight; and once send_error is set every send fails at once, which the
 * frees take as "closing anyway". */
static LIBSSH2_SEND_FUNC(send_callback) {
    mr_ssh_session *s = *abstract;
    flush_send_queue(s);
    if (s->send_error) return -s->send_error;
    size_t sent = 0;
    if (s->send_length == 0) {
        ssize_t n = send(socket, buffer, length, flags);
        if (n < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                s->send_error = errno;
                return -s->send_error;
            }
            n = 0;
        }
        sent = (size_t)n;
    }
    size_t rest = length - sent;
    if (rest == 0) return (ssize_t)length;
    if (s->send_length + rest > SEND_QUEUE_LIMIT) {
        s->send_error = ENOBUFS;
        return -s->send_error;
    }
    if (s->send_length + rest > s->send_capacity) {
        /* Ciphertext only: no need to wipe what realloc leaves behind. */
        size_t capacity = s->send_capacity ? s->send_capacity : 16384;
        while (capacity < s->send_length + rest) capacity *= 2;
        uint8_t *grown = realloc(s->send_queue, capacity);
        if (!grown) {
            s->send_error = ENOMEM;
            return -s->send_error;
        }
        s->send_queue = grown;
        s->send_capacity = capacity;
    }
    if (s->send_offset) {
        memmove(s->send_queue, s->send_queue + s->send_offset, s->send_length - s->send_offset);
        s->send_length -= s->send_offset;
        s->send_offset = 0;
    }
    memcpy(s->send_queue + s->send_length, (const uint8_t *)buffer + sent, rest);
    s->send_length += rest;
    return (ssize_t)length;
}

/* libssh2's recv, as its own, noting that bytes came in: the run loop then
 * looks for data a call pulled in for a channel other than its own. */
static LIBSSH2_RECV_FUNC(recv_callback) {
    mr_ssh_session *s = *abstract;
    ssize_t n = recv(socket, buffer, length, flags);
    if (n < 0) return errno == EWOULDBLOCK || errno == EINTR ? -EAGAIN : -errno;
    if (n > 0) s->received = 1;
    return n;
}

/* Waits until the socket is ready in the directions libssh2 is blocked on
 * (plus extra_events), or the wake pipe fires, or timeout_ms passes (-1
 * waits for ever). Sends the send queue on meanwhile. Returns -1 when a stop
 * is requested. */
static int wait_io(mr_ssh_session *s, short extra_events, int timeout_ms, mr_forwarder *forwarder);

static int wait_socket(mr_ssh_session *s, short extra_events, int timeout_ms) {
    return wait_io(s, extra_events, timeout_ms, NULL);
}

/* wait_socket, plus a forwarder's listeners and tunnels. */
static int wait_io(mr_ssh_session *s, short extra_events, int timeout_ms, mr_forwarder *forwarder) {
    struct pollfd fds[2 + MR_SSH_MAX_FORWARDS + MR_SSH_MAX_TUNNELS];
    short events = extra_events;
    flush_send_queue(s);
    /* libssh2 itself never waits for the socket to drain (send_callback):
     * the queue does. */
    if (s->send_length && !s->send_error) events |= POLLOUT;
    if (s->ssh && (libssh2_session_block_directions(s->ssh) & LIBSSH2_SESSION_BLOCK_INBOUND)) {
        events |= POLLIN;
    }
    fds[0].fd = s->socket_fd;
    fds[0].events = events;
    fds[0].revents = 0;
    fds[1].fd = s->wake_pipe[0];
    fds[1].events = POLLIN;
    fds[1].revents = 0;
    nfds_t count = 2 + (nfds_t)mr_forwarder_fill_pollfds(forwarder, fds + 2);
    int rc = poll(fds, count, timeout_ms);
    if (rc > 0 && (fds[1].revents & POLLIN)) drain_wake_pipe(s);
    if (rc > 0 && (fds[0].revents & POLLOUT)) flush_send_queue(s);
    if (stop_requested(s)) return -1;
    return rc;
}

/* Runs a non-blocking libssh2 call until it stops saying EAGAIN. Breaks out
 * with rc = LIBSSH2_ERROR_EAGAIN on stop or when deadline (ms, 0 = none)
 * passes, which callers treat as cancelled/timed out. */
#define SSH_RETRY(s, rc, deadline, call)                                          \
    do {                                                                          \
        for (;;) {                                                                \
            (rc) = (call);                                                        \
            if ((rc) != LIBSSH2_ERROR_EAGAIN) break;                              \
            int remaining_ = -1;                                                  \
            if ((deadline) != 0) {                                                \
                int64_t left_ = (deadline) - now_ms();                            \
                if (left_ <= 0) break;                                            \
                remaining_ = (int)left_;                                          \
            }                                                                     \
            if (wait_socket((s), 0, remaining_) < 0) break;                       \
        }                                                                         \
    } while (0)

static mr_ssh_failure failure_for_errno(int err) {
    switch (err) {
    case ECONNREFUSED: return MR_SSH_FAILURE_REFUSED;
    case ETIMEDOUT: return MR_SSH_FAILURE_TIMEOUT;
    case ENETUNREACH:
    case EHOSTUNREACH:
    case ENETDOWN:
    case EHOSTDOWN:
    case EADDRNOTAVAIL: return MR_SSH_FAILURE_UNREACHABLE;
    default: return MR_SSH_FAILURE_UNREACHABLE;
    }
}

/* ---- the run thread: name lookup ------------------------------------------ */

/* getaddrinfo cannot be interrupted, and may block for as long as the system
 * resolver likes. So it runs on a detached thread of its own, and the run
 * thread waits for it, for a stop, or for the connect deadline, whichever is
 * first. The lookup is shared by the two threads and freed by whichever lets
 * go of it last: a run thread that gives up just lets go, and the lookup
 * thread frees it once getaddrinfo returns. It never touches the session. */
typedef struct {
    pthread_mutex_t lock;
    int references;  /* under lock */
    int done;        /* under lock */
    int status;      /* getaddrinfo's, once done */
    struct addrinfo *results;
    /* The lookup thread writes a byte once done, to wake the run thread's
     * poll. Its own pipe, not the session's, which may be gone by then. */
    int pipe[2];
    char *host;
    char port[8];
} lookup;

#ifdef MR_SSH_TEST_HOOKS
/* Tests only (CMakeLists.txt): a name whose lookup hangs for a while, then
 * fails. */
#define TEST_SLOW_LOOKUP_HOST "slow-lookup.mremote.test"
#define TEST_SLOW_LOOKUP_MS 2000
#endif

static void lookup_release(lookup *l) {
    pthread_mutex_lock(&l->lock);
    int last = --l->references == 0;
    pthread_mutex_unlock(&l->lock);
    if (!last) return;
    if (l->results) freeaddrinfo(l->results);
    close(l->pipe[0]);
    close(l->pipe[1]);
    free(l->host);
    pthread_mutex_destroy(&l->lock);
    free(l);
}

static void *lookup_thread(void *argument) {
    lookup *l = argument;
    struct addrinfo hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    struct addrinfo *results = NULL;
    int status;
#ifdef MR_SSH_TEST_HOOKS
    if (strcmp(l->host, TEST_SLOW_LOOKUP_HOST) == 0) {
        usleep(TEST_SLOW_LOOKUP_MS * 1000);
        status = EAI_NONAME;
    } else
#endif
    status = getaddrinfo(l->host, l->port, &hints, &results);
    pthread_mutex_lock(&l->lock);
    l->status = status;
    l->results = results;
    l->done = 1;
    pthread_mutex_unlock(&l->lock);
    const char byte = 1;
    ssize_t ignored = write(l->pipe[1], &byte, 1);
    (void)ignored;
    lookup_release(l);
    return NULL;
}

/* Resolves host. Returns its addresses (freeaddrinfo them), or NULL with
 * failure and detail set: cancelled on a stop, timed out at deadline. */
static struct addrinfo *resolve(mr_ssh_session *s, const char *host, uint16_t port, int64_t deadline,
                                mr_ssh_failure *failure, int32_t *detail) {
    lookup *l = calloc(1, sizeof *l);
    if (!l) {
        *failure = MR_SSH_FAILURE_INTERNAL;
        return NULL;
    }
    l->pipe[0] = l->pipe[1] = -1;
    l->host = copy_string(host, MR_SSH_MAX_HOST_BYTES);
    snprintf(l->port, sizeof l->port, "%u", (unsigned)port);
    if (!l->host || pipe(l->pipe) != 0) {
        *detail = errno;
        if (l->pipe[0] >= 0) close(l->pipe[0]);
        if (l->pipe[1] >= 0) close(l->pipe[1]);
        free(l->host);
        free(l);
        *failure = MR_SSH_FAILURE_INTERNAL;
        return NULL;
    }
    pthread_mutex_init(&l->lock, NULL);
    l->references = 2;

    pthread_attr_t attributes;
    pthread_t thread;
    pthread_attr_init(&attributes);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    int error = pthread_create(&thread, &attributes, lookup_thread, l);
    pthread_attr_destroy(&attributes);
    if (error != 0) {
        l->references = 1;
        lookup_release(l);
        *failure = MR_SSH_FAILURE_INTERNAL;
        *detail = error;
        return NULL;
    }

    struct addrinfo *results = NULL;
    for (;;) {
        if (stop_requested(s)) {
            *failure = MR_SSH_FAILURE_CANCELLED;
            break;
        }
        pthread_mutex_lock(&l->lock);
        int done = l->done;
        if (done) {
            results = l->results;
            l->results = NULL;
            if (l->status != 0 || !results) {
                if (results) freeaddrinfo(results);
                results = NULL;
                *failure = MR_SSH_FAILURE_NAME_RESOLUTION;
                *detail = l->status;
            }
        }
        pthread_mutex_unlock(&l->lock);
        if (done) break;
        int64_t left = deadline - now_ms();
        if (left <= 0) {
            *failure = MR_SSH_FAILURE_TIMEOUT;
            *detail = ETIMEDOUT;
            break;
        }
        struct pollfd fds[2] = {
            { .fd = l->pipe[0], .events = POLLIN, .revents = 0 },
            { .fd = s->wake_pipe[0], .events = POLLIN, .revents = 0 },
        };
        if (poll(fds, 2, (int)left) > 0 && (fds[1].revents & POLLIN)) drain_wake_pipe(s);
    }
    lookup_release(l);
    return results;
}

/* Connects to the first address of host that answers, by deadline. Returns
 * 0, or -1 with failure and detail set. */
static int connect_host(mr_ssh_session *s, const char *host, uint16_t port, int64_t deadline,
                        mr_ssh_failure *failure, int32_t *detail) {
    struct addrinfo *results = resolve(s, host, port, deadline, failure, detail);
    if (!results) return -1;

    int last_error = ETIMEDOUT;
    for (struct addrinfo *ai = results; ai; ai = ai->ai_next) {
        int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            last_error = errno;
            continue;
        }
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
        if (set_nonblocking(fd) != 0) {
            last_error = errno;
            close(fd);
            continue;
        }
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
            s->socket_fd = fd;
            freeaddrinfo(results);
            return 0;
        }
        if (errno != EINPROGRESS) {
            last_error = errno;
            close(fd);
            continue;
        }
        s->socket_fd = fd;
        for (;;) {
            int64_t left = deadline - now_ms();
            if (left <= 0) {
                last_error = ETIMEDOUT;
                break;
            }
            int rc = wait_socket(s, POLLOUT, (int)left);
            if (rc < 0) {
                close(fd);
                s->socket_fd = -1;
                freeaddrinfo(results);
                *failure = MR_SSH_FAILURE_CANCELLED;
                return -1;
            }
            if (rc == 0) continue;
            int err = 0;
            socklen_t len = sizeof err;
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
            if (err == 0) {
                /* poll may have returned for the wake pipe alone. */
                struct pollfd check = { .fd = fd, .events = POLLOUT, .revents = 0 };
                if (poll(&check, 1, 0) > 0 && (check.revents & POLLOUT)) {
                    freeaddrinfo(results);
                    return 0;
                }
                continue;
            }
            last_error = err;
            break;
        }
        close(fd);
        s->socket_fd = -1;
        if (now_ms() >= deadline) break;
    }
    freeaddrinfo(results);
    *failure = failure_for_errno(last_error);
    *detail = last_error;
    return -1;
}

/* ---- the run thread: SOCKS5 ----------------------------------------------- */

/* Sends or receives exactly length bytes on the socket by deadline. Returns 0,
 * or -1 with failure set: cancelled, timed out, or (errno in detail, or 0 for
 * an orderly close) disconnected. */
static int socks_io(mr_ssh_session *s, int sending, uint8_t *bytes, size_t length, int64_t deadline,
                    mr_ssh_failure *failure, int32_t *detail) {
    size_t done = 0;
    while (done < length) {
        ssize_t n = sending ? send(s->socket_fd, bytes + done, length - done, 0)
                            : recv(s->socket_fd, bytes + done, length - done, 0);
        if (n > 0) {
            done += (size_t)n;
            continue;
        }
        if (n == 0 || (errno != EWOULDBLOCK && errno != EINTR)) {
            *failure = MR_SSH_FAILURE_PROXY;
            *detail = n == 0 ? -1 : errno;
            return -1;
        }
        int64_t left = deadline - now_ms();
        if (left <= 0) {
            *failure = MR_SSH_FAILURE_TIMEOUT;
            *detail = ETIMEDOUT;
            return -1;
        }
        struct pollfd fds[2] = {
            { .fd = s->socket_fd, .events = sending ? POLLOUT : POLLIN, .revents = 0 },
            { .fd = s->wake_pipe[0], .events = POLLIN, .revents = 0 },
        };
        if (poll(fds, 2, (int)left) > 0 && (fds[1].revents & POLLIN)) drain_wake_pipe(s);
        if (stop_requested(s)) {
            *failure = MR_SSH_FAILURE_CANCELLED;
            return -1;
        }
    }
    return 0;
}

/* What a SOCKS5 reply code says, as a failure. */
static mr_ssh_failure failure_for_socks_reply(uint8_t reply) {
    switch (reply) {
    case 3: /* network unreachable */
    case 4: /* host unreachable */
        return MR_SSH_FAILURE_UNREACHABLE;
    case 5: return MR_SSH_FAILURE_REFUSED;
    case 6: return MR_SSH_FAILURE_TIMEOUT; /* TTL expired */
    default: return MR_SSH_FAILURE_PROXY;
    }
}

/* Asks the proxy on the connected socket to connect to host:port (RFC 1928,
 * no sign-in). The host goes as a domain name - the proxy resolves it -
 * unless it is an IP literal. Returns 0, or -1 with failure and detail set. */
static int socks5_connect(mr_ssh_session *s, const char *host, uint16_t port, int64_t deadline,
                          mr_ssh_failure *failure, int32_t *detail) {
    uint8_t buffer[3 + 255 + 255];
    /* Version 5, one method: no sign-in, or user name and password (RFC 1929). */
    uint8_t method = s->proxy_username ? 2 : 0;
    buffer[0] = 5;
    buffer[1] = 1;
    buffer[2] = method;
    if (socks_io(s, 1, buffer, 3, deadline, failure, detail) != 0) return -1;
    if (socks_io(s, 0, buffer, 2, deadline, failure, detail) != 0) return -1;
    if (buffer[0] != 5) {
        *failure = MR_SSH_FAILURE_PROXY;
        *detail = -1;
        return -1;
    }
    if (buffer[1] != method) {
        /* 0xFF: none of ours. Anything else is a method we did not offer. */
        *failure = MR_SSH_FAILURE_PROXY;
        *detail = buffer[1] == 0xFF ? 0xFF : -1;
        return -1;
    }
    if (method == 2) {
        size_t user = strlen(s->proxy_username), password = strlen(s->proxy_password), n = 0;
        buffer[n++] = 1;
        buffer[n++] = (uint8_t)user;
        memcpy(buffer + n, s->proxy_username, user);
        n += user;
        buffer[n++] = (uint8_t)password;
        memcpy(buffer + n, s->proxy_password, password);
        n += password;
        int sent = socks_io(s, 1, buffer, n, deadline, failure, detail);
        wipe(buffer, sizeof buffer);
        if (sent != 0) return -1;
        if (socks_io(s, 0, buffer, 2, deadline, failure, detail) != 0) return -1;
        if (buffer[0] != 1 || buffer[1] != 0) {
            /* The proxy refused the sign-in: detail 0xFE. */
            *failure = MR_SSH_FAILURE_PROXY;
            *detail = buffer[0] == 1 ? 0xFE : -1;
            return -1;
        }
    }

    size_t length = 0;
    buffer[length++] = 5;
    buffer[length++] = 1; /* CONNECT */
    buffer[length++] = 0;
    struct in_addr v4;
    struct in6_addr v6;
    if (inet_pton(AF_INET, host, &v4) == 1) {
        buffer[length++] = 1;
        memcpy(buffer + length, &v4, 4);
        length += 4;
    } else if (inet_pton(AF_INET6, host, &v6) == 1) {
        buffer[length++] = 4;
        memcpy(buffer + length, &v6, 16);
        length += 16;
    } else {
        size_t name_length = strlen(host); /* at most 255: create checked */
        buffer[length++] = 3;
        buffer[length++] = (uint8_t)name_length;
        memcpy(buffer + length, host, name_length);
        length += name_length;
    }
    buffer[length++] = (uint8_t)(port >> 8);
    buffer[length++] = (uint8_t)(port & 0xFF);
    if (socks_io(s, 1, buffer, length, deadline, failure, detail) != 0) return -1;

    /* Version, reply, reserved, address type; then the bound address, which
     * is read and dropped so that the SSH banner starts clean. */
    if (socks_io(s, 0, buffer, 4, deadline, failure, detail) != 0) return -1;
    if (buffer[0] != 5) {
        *failure = MR_SSH_FAILURE_PROXY;
        *detail = -1;
        return -1;
    }
    if (buffer[1] != 0) {
        *failure = failure_for_socks_reply(buffer[1]);
        *detail = buffer[1];
        return -1;
    }
    size_t rest;
    switch (buffer[3]) {
    case 1: rest = 4 + 2; break;
    case 4: rest = 16 + 2; break;
    case 3:
        if (socks_io(s, 0, buffer, 1, deadline, failure, detail) != 0) return -1;
        rest = (size_t)buffer[0] + 2;
        break;
    default:
        *failure = MR_SSH_FAILURE_PROXY;
        *detail = -1;
        return -1;
    }
    return socks_io(s, 0, buffer, rest, deadline, failure, detail);
}

/* Connects to the server, through the proxy when there is one. The lookups,
 * the connects and the proxy's handshake share connect_timeout_ms. Returns
 * 0, or -1 with failure and detail set. */
static int connect_socket(mr_ssh_session *s, mr_ssh_failure *failure, int32_t *detail) {
    if (s->has_transport) return 0;  /* already connected, through a jump host */
    int64_t deadline = now_ms() + s->connect_timeout_ms;
    if (!s->proxy_host) return connect_host(s, s->host, s->port, deadline, failure, detail);

    if (connect_host(s, s->proxy_host, s->proxy_port, deadline, failure, detail) != 0) {
        /* The proxy's own name, refusal or silence. */
        if (*failure != MR_SSH_FAILURE_CANCELLED && *failure != MR_SSH_FAILURE_INTERNAL) {
            *failure = MR_SSH_FAILURE_PROXY_UNREACHABLE;
        }
        return -1;
    }
    if (socks5_connect(s, s->host, s->port, deadline, failure, detail) != 0) {
        close(s->socket_fd);
        s->socket_fd = -1;
        return -1;
    }
    return 0;
}

static mr_ssh_failure failure_for_libssh2(int rc) {
    switch (rc) {
    case LIBSSH2_ERROR_KEX_FAILURE:
    case LIBSSH2_ERROR_METHOD_NOT_SUPPORTED:
    case LIBSSH2_ERROR_METHOD_NONE:
        return MR_SSH_FAILURE_NEGOTIATION;
    case LIBSSH2_ERROR_TIMEOUT:
        return MR_SSH_FAILURE_TIMEOUT;
    case LIBSSH2_ERROR_SOCKET_DISCONNECT:
    case LIBSSH2_ERROR_SOCKET_RECV:
    case LIBSSH2_ERROR_SOCKET_SEND:
    case LIBSSH2_ERROR_SOCKET_TIMEOUT:
        return MR_SSH_FAILURE_DISCONNECTED;
    case LIBSSH2_ERROR_ALLOC:
        return MR_SSH_FAILURE_INTERNAL;
    default:
        return MR_SSH_FAILURE_PROTOCOL;
    }
}

static mr_ssh_host_key_type host_key_type(int libssh2_type) {
    switch (libssh2_type) {
    case LIBSSH2_HOSTKEY_TYPE_RSA: return MR_SSH_HOST_KEY_RSA;
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_256: return MR_SSH_HOST_KEY_ECDSA_256;
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_384: return MR_SSH_HOST_KEY_ECDSA_384;
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_521: return MR_SSH_HOST_KEY_ECDSA_521;
    case LIBSSH2_HOSTKEY_TYPE_ED25519: return MR_SSH_HOST_KEY_ED25519;
    default: return MR_SSH_HOST_KEY_UNKNOWN;
    }
}

static const char *host_key_name(mr_ssh_host_key_type type) {
    switch (type) {
    case MR_SSH_HOST_KEY_RSA: return "ssh-rsa";
    case MR_SSH_HOST_KEY_ECDSA_256: return "ecdsa-sha2-nistp256";
    case MR_SSH_HOST_KEY_ECDSA_384: return "ecdsa-sha2-nistp384";
    case MR_SSH_HOST_KEY_ECDSA_521: return "ecdsa-sha2-nistp521";
    case MR_SSH_HOST_KEY_ED25519: return "ssh-ed25519";
    default: return "unknown";
    }
}

static int set_preferences(LIBSSH2_SESSION *ssh) {
    if (libssh2_session_method_pref(ssh, LIBSSH2_METHOD_KEX, kKexPreference) != 0) return -1;
    if (libssh2_session_method_pref(ssh, LIBSSH2_METHOD_HOSTKEY, kHostKeyPreference) != 0) return -1;
    if (libssh2_session_method_pref(ssh, LIBSSH2_METHOD_CRYPT_CS, kCipherPreference) != 0) return -1;
    if (libssh2_session_method_pref(ssh, LIBSSH2_METHOD_CRYPT_SC, kCipherPreference) != 0) return -1;
    if (libssh2_session_method_pref(ssh, LIBSSH2_METHOD_MAC_CS, kMacPreference) != 0) return -1;
    if (libssh2_session_method_pref(ssh, LIBSSH2_METHOD_MAC_SC, kMacPreference) != 0) return -1;
    if (libssh2_session_method_pref(ssh, LIBSSH2_METHOD_SIGN_ALGO, kSignPreference) != 0) return -1;
    return 0;
}

/* ---- the run thread: authentication ------------------------------------ */

static mr_ssh_auth_method parse_methods(const char *list) {
    mr_ssh_auth_method methods = 0;
    if (!list) return 0;
    const char *p = list;
    while (*p) {
        const char *end = strchr(p, ',');
        size_t length = end ? (size_t)(end - p) : strlen(p);
        if (length == 9 && strncmp(p, "publickey", 9) == 0) methods |= MR_SSH_AUTH_PUBLICKEY;
        else if (length == 8 && strncmp(p, "password", 8) == 0) methods |= MR_SSH_AUTH_PASSWORD;
        else if (length == 20 && strncmp(p, "keyboard-interactive", 20) == 0) {
            methods |= MR_SSH_AUTH_KEYBOARD_INTERACTIVE;
        }
        if (!end) break;
        p = end + 1;
    }
    return methods;
}


static int64_t step_deadline(void) { return now_ms() + MR_SSH_CHALLENGE_TIMEOUT_MS; }

/* libssh2 calls this from inside libssh2_userauth_keyboard_interactive_ex, on
 * the run thread, once per round of prompts. It blocks on the user. The
 * responses' text must come from the session allocator, wiping_alloc, which
 * libssh2 frees it with - wiped. */
static LIBSSH2_USERAUTH_KBDINT_RESPONSE_FUNC(kbd_callback) {
    mr_ssh_session *s = *abstract;
    size_t count = num_prompts > 0 ? (size_t)num_prompts : 0;
    if (s->kbd_cancelled || count > MR_SSH_MAX_KBD_PROMPTS || !s->callbacks.on_keyboard_interactive) {
        s->kbd_cancelled = 1;
        return;
    }
    mr_ssh_kbd_prompt list[MR_SSH_MAX_KBD_PROMPTS];
    for (size_t i = 0; i < count; i++) {
        list[i].text = prompts[i].text;
        list[i].length = prompts[i].length;
        list[i].echo = prompts[i].echo ? 1 : 0;
    }
    mr_ssh_kbd_request request = {
        .name = (const uint8_t *)name,
        .name_length = name_len > 0 ? (size_t)name_len : 0,
        .instruction = (const uint8_t *)instruction,
        .instruction_length = instruction_len > 0 ? (size_t)instruction_len : 0,
        .prompts = list,
        .prompt_count = count,
    };
    uint64_t id = open_challenge(s, CHALLENGE_KBD, count);
    s->callbacks.on_keyboard_interactive(s->context, id, &request);
    challenge_answer answer;
    memset(&answer, 0, sizeof answer);
    if (await_challenge(s, &answer) != 0 || answer.cancelled) {
        s->kbd_cancelled = 1;
        clear_answer(&answer);
        return;
    }
    s->kbd_deadline = step_deadline();
    for (size_t i = 0; i < count && i < answer.kbd_count; i++) {
        char *text = wiping_alloc(answer.kbd_lengths[i] ? answer.kbd_lengths[i] : 1, abstract);
        if (!text) break;
        if (answer.kbd_lengths[i]) memcpy(text, answer.kbd_answers[i], answer.kbd_lengths[i]);
        responses[i].text = text;
        responses[i].length = (unsigned int)answer.kbd_lengths[i];
    }
    clear_answer(&answer);
}

/* Returns 0 once signed in, or -1 with failure and detail set. */
static int authenticate(mr_ssh_session *s, mr_ssh_failure *failure, int32_t *detail) {
    unsigned int username_length = (unsigned int)strlen(s->username);
    const char *list = NULL;
    int64_t deadline = step_deadline();
    for (;;) {
        list = libssh2_userauth_list(s->ssh, s->username, username_length);
        if (list || libssh2_session_last_errno(s->ssh) != LIBSSH2_ERROR_EAGAIN) break;
        int64_t left = deadline - now_ms();
        if (left <= 0 || wait_socket(s, 0, (int)left) < 0) break;
    }
    if (!list) {
        if (libssh2_userauth_authenticated(s->ssh)) return 0;  /* "none" was enough */
        if (stop_requested(s)) {
            *failure = MR_SSH_FAILURE_CANCELLED;
        } else {
            int rc = libssh2_session_last_errno(s->ssh);
            *failure = rc == LIBSSH2_ERROR_EAGAIN ? MR_SSH_FAILURE_TIMEOUT : failure_for_libssh2(rc);
            *detail = rc;
        }
        return -1;
    }
    mr_ssh_auth_method offered = parse_methods(list);
    /* Without a callback the prompts could only be cancelled. */
    if (!s->callbacks.on_keyboard_interactive) offered &= ~(mr_ssh_auth_method)MR_SSH_AUTH_KEYBOARD_INTERACTIVE;
    if (!offered) {
        *failure = MR_SSH_FAILURE_AUTHENTICATION;
        return -1;
    }

    mr_ssh_auth_method rejected = 0;
    for (uint32_t attempt = 1; attempt <= MAX_AUTH_ATTEMPTS; attempt++) {
        mr_ssh_auth_request request = { .offered = offered, .attempt = attempt, .rejected = rejected };
        uint64_t id = open_challenge(s, CHALLENGE_AUTH, 0);
        s->callbacks.on_auth_request(s->context, id, &request);
        challenge_answer answer;
        if (await_challenge(s, &answer) != 0) {
            *failure = stop_requested(s) ? MR_SSH_FAILURE_CANCELLED : MR_SSH_FAILURE_TIMEOUT;
            return -1;
        }
        if (answer.cancelled || answer.method == 0 || !(answer.method & offered)) {
            clear_answer(&answer);
            *failure = MR_SSH_FAILURE_CANCELLED;
            return -1;
        }

        int rc = 0;
        deadline = step_deadline();
        switch (answer.method) {
        case MR_SSH_AUTH_PASSWORD:
            SSH_RETRY(s, rc, deadline,
                      libssh2_userauth_password_ex(s->ssh, s->username, username_length,
                                                   (const char *)answer.secret,
                                                   (unsigned int)answer.secret_length, NULL));
            break;
        case MR_SSH_AUTH_PUBLICKEY:
            SSH_RETRY(s, rc, deadline,
                      libssh2_userauth_publickey_frommemory(
                          s->ssh, s->username, username_length, NULL, 0,
                          (const char *)answer.secret, answer.secret_length,
                          answer.passphrase ? (const char *)answer.passphrase : NULL));
            break;
        case MR_SSH_AUTH_KEYBOARD_INTERACTIVE:
            s->kbd_cancelled = 0;
            s->kbd_deadline = deadline;
            SSH_RETRY(s, rc, s->kbd_deadline,
                      libssh2_userauth_keyboard_interactive_ex(s->ssh, s->username, username_length,
                                                              kbd_callback));
            break;
        default:
            rc = LIBSSH2_ERROR_METHOD_NOT_SUPPORTED;
            break;
        }
        mr_ssh_auth_method used = answer.method;
        clear_answer(&answer);

        if (rc == 0 && libssh2_userauth_authenticated(s->ssh)) return 0;
        if (stop_requested(s) || (used == MR_SSH_AUTH_KEYBOARD_INTERACTIVE && s->kbd_cancelled)) {
            *failure = MR_SSH_FAILURE_CANCELLED;
            return -1;
        }
        switch (rc) {
        case LIBSSH2_ERROR_AUTHENTICATION_FAILED:
        case LIBSSH2_ERROR_PUBLICKEY_UNVERIFIED:
        case LIBSSH2_ERROR_PASSWORD_EXPIRED:
        case LIBSSH2_ERROR_FILE:          /* a key libssh2 could not read */
        case LIBSSH2_ERROR_METHOD_NOT_SUPPORTED:
            rejected = used;
            continue;
        case LIBSSH2_ERROR_EAGAIN:
            *failure = MR_SSH_FAILURE_TIMEOUT;
            return -1;
        default:
            *failure = failure_for_libssh2(rc);
            *detail = rc;
            return -1;
        }
    }
    *failure = MR_SSH_FAILURE_AUTHENTICATION;
    return -1;
}

/* ---- the run thread: the shell ----------------------------------------- */

/* ---- channels -------------------------------------------------------------- */

static void report_channel(mr_ssh_session *s, term_channel *c, mr_ssh_channel_state state, int32_t detail) {
    if (s->callbacks.on_channel_state) s->callbacks.on_channel_state(s->context, c->id, state, detail);
}

static size_t deliver(mr_ssh_session *s, term_channel *c, const uint8_t *bytes, size_t length) {
    if (s->callbacks.on_channel_output) return s->callbacks.on_channel_output(s->context, c->id, bytes, length);
    /* A caller without channels only ever has the first shell. */
    return c->id == 0 ? s->callbacks.on_output(s->context, bytes, length) : length;
}

/* Hands a channel's held output to the caller. Returns 1 when all of it was
 * taken. */
static int deliver_held(mr_ssh_session *s, term_channel *c) {
    while (c->held_offset < c->held_length) {
        size_t remaining = c->held_length - c->held_offset;
        size_t taken = deliver(s, c, c->held_output + c->held_offset, remaining);
        if (taken > remaining) taken = remaining;
        if (taken == 0) return 0;
        c->held_offset += taken;
    }
    c->held_offset = c->held_length = 0;
    return 1;
}

/* Frees a libssh2 channel without waiting long: a close the server never
 * answers must not hold the loop up. */
static void free_libssh2_channel(mr_ssh_session *s, LIBSSH2_CHANNEL *channel) {
    if (!channel) return;
    int rc;
    int64_t deadline = now_ms() + CLOSE_TIMEOUT_MS;
    SSH_RETRY(s, rc, deadline, libssh2_channel_free(channel));
    (void)rc;
}

/* Opens a channel: a session channel, then a PTY and the shell, or the
 * command. Returns 0 or the libssh2 error (EAGAIN: stopped or timed out).
 * The rest of the connection waits meanwhile, bounded by the deadline;
 * what arrives for other channels queues inside libssh2. */
static int open_term_channel(mr_ssh_session *s, term_channel *c) {
    int64_t deadline = step_deadline();
    LIBSSH2_CHANNEL *channel = NULL;
    for (;;) {
        channel = libssh2_channel_open_session(s->ssh);
        if (channel || libssh2_session_last_errno(s->ssh) != LIBSSH2_ERROR_EAGAIN) break;
        int64_t left = deadline - now_ms();
        if (left <= 0 || wait_socket(s, 0, (int)left) < 0) break;
    }
    if (!channel) {
        int error = libssh2_session_last_errno(s->ssh);
        return error ? error : LIBSSH2_ERROR_CHANNEL_FAILURE;
    }
    int rc;
    SSH_RETRY(s, rc, deadline, libssh2_channel_handle_extended_data2(channel, LIBSSH2_CHANNEL_EXTENDED_DATA_MERGE));
    if (c->kind == MR_SSH_CHANNEL_SHELL) {
        pthread_mutex_lock(&s->lock);
        uint16_t columns = c->columns, rows = c->rows, pw = c->pixel_width, ph = c->pixel_height;
        c->resize_pending = 0;
        pthread_mutex_unlock(&s->lock);
        SSH_RETRY(s, rc, deadline,
                  libssh2_channel_request_pty_ex(channel, s->term, (unsigned int)strlen(s->term),
                                                 NULL, 0, columns, rows, pw, ph));
        if (rc == 0) SSH_RETRY(s, rc, deadline, libssh2_channel_shell(channel));
    } else {
        SSH_RETRY(s, rc, deadline, libssh2_channel_exec(channel, c->command));
    }
    if (rc == 0 && !c->held_output) {
        c->held_output = malloc(READ_CHUNK);
        if (!c->held_output) rc = LIBSSH2_ERROR_ALLOC;
    }
    if (rc != 0) {
        free_libssh2_channel(s, channel);
        return rc;
    }
    c->channel = channel;
    return 0;
}

/* Takes an ended channel out: nobody can reach it after this. */
static void remove_channel(mr_ssh_session *s, term_channel *c) {
    pthread_mutex_lock(&s->lock);
    c->phase = PHASE_DONE;
    for (size_t i = 0; i < s->channel_count; i++) {
        if (s->channels[i] != c) continue;
        memmove(&s->channels[i], &s->channels[i + 1], (s->channel_count - i - 1) * sizeof s->channels[0]);
        s->channels[--s->channel_count] = NULL;
        break;
    }
    pthread_mutex_unlock(&s->lock);
    free_libssh2_channel(s, c->channel);
    c->channel = NULL;
    channel_free(c);
}

/* Closes our end and waits, briefly, for the server's: the exit status comes
 * with it. */
static int32_t close_and_collect(mr_ssh_session *s, term_channel *c) {
    int32_t exit_status = -1;
    int rc;
    int64_t deadline = now_ms() + CLOSE_TIMEOUT_MS;
    SSH_RETRY(s, rc, deadline, libssh2_channel_close(c->channel));
    if (rc == 0) {
        SSH_RETRY(s, rc, deadline, libssh2_channel_wait_closed(c->channel));
        exit_status = libssh2_channel_get_exit_status(c->channel);
    }
    return exit_status;
}

/* One round of an open channel's I/O. Returns 0; 1 when it ended (its end
 * reported, *exit_status set, and it is removed by the caller); or a
 * negative libssh2 error, which ends the session. */
static int step_channel(mr_ssh_session *s, term_channel *c, uint8_t *buffer, int32_t *exit_status) {
    pthread_mutex_lock(&s->lock);
    int resume = c->resume_requested;
    c->resume_requested = 0;
    int resize = c->resize_pending;
    int close_requested = c->close_requested;
    uint16_t columns = c->columns, rows = c->rows, pw = c->pixel_width, ph = c->pixel_height;
    pthread_mutex_unlock(&s->lock);
    if (c->paused && resume && deliver_held(s, c)) c->paused = 0;
    c->want_write = 0;
    c->resize_blocked = 0;

    if (close_requested) {
        *exit_status = close_and_collect(s, c);
        report_channel(s, c, MR_SSH_CHANNEL_CLOSED, *exit_status);
        return 1;
    }

    /* A send never waits for the socket here - send_callback queues what it
     * does not take, and wait_io polls POLLOUT while anything is queued - so
     * an EAGAIN means waiting for inbound data: a reply, a window
     * adjustment, a key exchange. */
    if (resize && c->kind == MR_SSH_CHANNEL_SHELL) {
        if (!c->resize_in_flight) {
            c->sent_columns = columns;
            c->sent_rows = rows;
            c->sent_pw = pw;
            c->sent_ph = ph;
        }
        int rc = libssh2_channel_request_pty_size_ex(c->channel, c->sent_columns, c->sent_rows,
                                                     c->sent_pw, c->sent_ph);
        c->resize_blocked = rc == LIBSSH2_ERROR_EAGAIN;
        c->resize_in_flight = c->resize_blocked;
        if (!c->resize_blocked) {
            pthread_mutex_lock(&s->lock);
            /* Only if what went out is still the size: else the newer one is
             * sent next. */
            if (c->columns == c->sent_columns && c->rows == c->sent_rows &&
                c->pixel_width == c->sent_pw && c->pixel_height == c->sent_ph) {
                c->resize_pending = 0;
            }
            pthread_mutex_unlock(&s->lock);
        }
    } else if (resize) {
        pthread_mutex_lock(&s->lock);
        c->resize_pending = 0;
        pthread_mutex_unlock(&s->lock);
    }

    /* Input, while the send queue has room for it. */
    for (;;) {
        if (send_congested(s)) {
            c->want_write = 1;
            break;
        }
        uint8_t chunk[WRITE_CHUNK];
        pthread_mutex_lock(&s->lock);
        size_t length = c->input_length < WRITE_CHUNK ? c->input_length : WRITE_CHUNK;
        if (length) memcpy(chunk, c->input, length);
        pthread_mutex_unlock(&s->lock);
        if (!length) break;
        ssize_t n = libssh2_channel_write_ex(c->channel, 0, (const char *)chunk, length);
        wipe(chunk, length);
        /* 0: the window is used up. */
        if (n == LIBSSH2_ERROR_EAGAIN || n == 0) {
            c->want_write = 1;
            break;
        }
        if (n < 0) return (int)n;
        pthread_mutex_lock(&s->lock);
        memmove(c->input, c->input + n, c->input_length - (size_t)n);
        c->input_length -= (size_t)n;
        pthread_mutex_unlock(&s->lock);
    }

    /* Output. While paused nothing is read: libssh2 stops adjusting the
     * window, and the server stops sending once it is used up. */
    while (!c->paused) {
        ssize_t n = libssh2_channel_read_ex(c->channel, 0, (char *)buffer, READ_CHUNK);
        if (n == LIBSSH2_ERROR_EAGAIN || n == 0) break;
        if (n < 0) return (int)n;
        memcpy(c->held_output, buffer, (size_t)n);
        c->held_length = (size_t)n;
        c->held_offset = 0;
        if (!deliver_held(s, c)) c->paused = 1;
    }
    /* While paused the transport is still read, without taking the channel's
     * data: a read of 0 bytes. Forwards, other channels and keepalive replies
     * keep moving, a hang-up is noticed, and the socket does not stay
     * readable, which would make poll spin. What arrives for this channel
     * queues inside libssh2, bounded by its window, which grows back only by
     * what the caller has taken. */
    if (c->paused) {
        ssize_t n = libssh2_channel_read_ex(c->channel, 0, (char *)buffer, 0);
        if (n < 0 && n != LIBSSH2_ERROR_EAGAIN) return (int)n;
    }

    if (!c->paused && libssh2_channel_eof(c->channel)) {
        *exit_status = close_and_collect(s, c);
        report_channel(s, c, MR_SSH_CHANNEL_CLOSED, *exit_status);
        return 1;
    }
    return 0;
}

/* Opens what the caller asked for since the last round. A refusal is the
 * channel's alone: reported, and the session goes on. */
static void open_pending_channels(mr_ssh_session *s) {
    for (;;) {
        term_channel *c = NULL;
        pthread_mutex_lock(&s->lock);
        for (size_t i = 0; i < s->channel_count; i++) {
            if (s->channels[i]->phase == PHASE_PENDING) {
                c = s->channels[i];
                break;
            }
        }
        int closed = c && c->close_requested;
        pthread_mutex_unlock(&s->lock);
        if (!c || stop_requested(s)) return;
        if (c->kind == MR_SSH_CHANNEL_SHELL) s->had_shell = 1;
        if (closed) {
            report_channel(s, c, MR_SSH_CHANNEL_CLOSED, -1);
            remove_channel(s, c);
            continue;
        }
        int rc = open_term_channel(s, c);
        if (rc != 0) {
            if (stop_requested(s)) return;
            report_channel(s, c, MR_SSH_CHANNEL_FAILED, rc);
            remove_channel(s, c);
            continue;
        }
        pthread_mutex_lock(&s->lock);
        c->phase = PHASE_OPEN;
        pthread_mutex_unlock(&s->lock);
        report_channel(s, c, MR_SSH_CHANNEL_OPEN, 0);
    }
}

/* Under the lock: shells open or on their way. */
static size_t live_shells(mr_ssh_session *s) {
    size_t count = 0;
    for (size_t i = 0; i < s->channel_count; i++) {
        if (s->channels[i]->kind == MR_SSH_CHANNEL_SHELL && s->channels[i]->phase != PHASE_DONE) count++;
    }
    return count;
}

static void report_forward(void *context, size_t index, int32_t error) {
    mr_ssh_session *s = context;
    if (s->callbacks.on_forward) s->callbacks.on_forward(s->context, index, error);
}

/* Hands the streams opened meanwhile to the forwarder. One it cannot take
 * (no forwarder, its tunnels all in use) is closed: its caller reads EOF. */
static void adopt_pending_streams(mr_ssh_session *s, mr_forwarder *forwarder) {
    pthread_mutex_lock(&s->lock);
    for (size_t i = 0; i < s->pending_stream_count; i++) {
        if (mr_forwarder_add_stream(forwarder, s->pending_streams[i].host, s->pending_streams[i].port,
                                    s->pending_streams[i].fd) != 0) {
            close(s->pending_streams[i].fd);
        }
        free(s->pending_streams[i].host);
    }
    s->pending_stream_count = 0;
    pthread_mutex_unlock(&s->lock);
}

/* The connected loop. Returns when the last shell ends, the connection
 * drops, or a stop is requested; reports the final state itself. */
static void run_shell(mr_ssh_session *s) {
    uint8_t *buffer = malloc(READ_CHUNK);
    if (!buffer) {
        report_state(s, MR_SSH_STATE_FAILED, MR_SSH_FAILURE_INTERNAL, 0);
        return;
    }
    if (s->keepalive_seconds) libssh2_keepalive_config(s->ssh, 1, s->keepalive_seconds);
    /* Always, for the streams (ABI 5), if not for forwards. */
    mr_forwarder *forwarder = mr_forwarder_create(s->ssh, s->forwards, s->forward_count, report_forward,
                                                  congested_callback, s);
    /* Out of memory: the shell goes on without them. */
    if (!forwarder) {
        for (size_t i = 0; i < s->forward_count; i++) report_forward(s, i, ENOMEM);
    }

    int32_t last_exit = -1;
    for (;;) {
        if (stop_requested(s)) {
            report_state(s, MR_SSH_STATE_CLOSED, MR_SSH_FAILURE_CANCELLED, -1);
            break;
        }
        s->received = 0;
        open_pending_channels(s);
        adopt_pending_streams(s, forwarder);
        if (stop_requested(s)) continue;

        /* Every open channel, in a snapshot: only this thread removes them,
         * and one opened meanwhile waits for the next round. */
        term_channel *open[MR_SSH_MAX_CHANNELS];
        size_t open_count = 0;
        pthread_mutex_lock(&s->lock);
        for (size_t i = 0; i < s->channel_count; i++) {
            if (s->channels[i]->phase == PHASE_OPEN) open[open_count++] = s->channels[i];
        }
        pthread_mutex_unlock(&s->lock);

        int fatal = 0;
        for (size_t i = 0; i < open_count && !fatal; i++) {
            int32_t exit_status = -1;
            int rc = step_channel(s, open[i], buffer, &exit_status);
            if (rc < 0) {
                report_state(s, MR_SSH_STATE_FAILED, failure_for_libssh2(rc), rc);
                fatal = 1;
            } else if (rc == 1) {
                if (open[i]->kind == MR_SSH_CHANNEL_SHELL) last_exit = exit_status;
                remove_channel(s, open[i]);
                open[i] = NULL;
            }
        }
        if (fatal) break;

        pthread_mutex_lock(&s->lock);
        int ended = s->had_shell && live_shells(s) == 0;
        pthread_mutex_unlock(&s->lock);
        if (ended) {
            report_state(s, MR_SSH_STATE_CLOSED, MR_SSH_FAILURE_NONE, last_exit);
            break;
        }

        /* Forwards. Their reads can pull the shells' packets in too, so any
         * progress loops round before polling again. */
        int forwarded = mr_forwarder_step(forwarder);
        if (forwarded < 0) {
            report_state(s, MR_SSH_STATE_FAILED, failure_for_libssh2(forwarded), forwarded);
            break;
        }

        int timeout_ms = -1;
        if (s->keepalive_seconds) {
            int next = 0;
            int rc = libssh2_keepalive_send(s->ssh, &next);
            if (rc != 0 && rc != LIBSSH2_ERROR_EAGAIN) {
                report_state(s, MR_SSH_STATE_FAILED, failure_for_libssh2(rc), rc);
                break;
            }
            timeout_ms = next > 0 ? next * 1000 : 1000;
        }
        /* A closing tunnel's deadline. */
        int forward_timeout = mr_forwarder_timeout_ms(forwarder);
        if (forward_timeout >= 0 && (timeout_ms < 0 || forward_timeout < timeout_ms)) {
            timeout_ms = forward_timeout;
        }
        int more = 0;
        pthread_mutex_lock(&s->lock);
        if (s->pending_stream_count) more = 1;
        for (size_t i = 0; i < s->channel_count && !more; i++) {
            term_channel *c = s->channels[i];
            if (c->phase == PHASE_PENDING || c->close_requested) more = 1;
            else if (c->phase == PHASE_OPEN) {
                more = (c->resize_pending && !c->resize_blocked) || (c->input_length && !c->want_write) ||
                       (c->paused && c->resume_requested);
            }
        }
        pthread_mutex_unlock(&s->lock);
        if (more || forwarded > 0) continue;
        /* A call reads whatever the socket has, for every channel, and may
         * say EAGAIN for its own: a tunnel's read can pull in a shell's data,
         * or another channel's, after that channel's read this round. The
         * socket is then no longer readable, so that data is read now, not
         * on the next unrelated packet. Only when bytes came in this round:
         * what was already waiting when its channel's read said EAGAIN (a
         * read blocked behind a key exchange) is not retried until more
         * arrives, so this never spins. */
        if (s->received) {
            int waiting = mr_forwarder_data_waiting(forwarder);
            for (size_t i = 0; i < open_count && !waiting; i++) {
                if (!open[i] || open[i]->paused) continue;
                unsigned long queued = 0;
                libssh2_channel_window_read_ex(open[i]->channel, &queued, NULL);
                waiting = queued > 0;
            }
            if (waiting) continue;
        }

        /* Always readable: paused or not, the loop reads whatever arrives. */
        if (wait_io(s, POLLIN, timeout_ms, forwarder) < 0) continue;  /* the loop reports the stop */
    }
    mr_forwarder_destroy(forwarder);
    wipe_free(buffer, READ_CHUNK);
}

/* Always finishes promptly and frees everything, whatever state the
 * connection is in. */
static void close_connection(mr_ssh_session *s) {
    if (s->ssh) {
        /* Best effort and bounded: a goodbye, and what is still queued, if
         * the socket takes it soon. The server may be gone, or not reading
         * (a stop in the middle of a paste). The disconnect only queues, so
         * it never says EAGAIN; and a stop request must not cut this short,
         * so wait directly. */
        libssh2_session_disconnect_ex(s->ssh, SSH_DISCONNECT_BY_APPLICATION, "closed", "");
        int64_t deadline = now_ms() + CLOSE_TIMEOUT_MS;
        for (;;) {
            flush_send_queue(s);
            if (!s->send_length || s->send_error) break;
            int64_t left = deadline - now_ms();
            if (left <= 0) break;
            struct pollfd fd = { .fd = s->socket_fd, .events = POLLOUT, .revents = 0 };
            if (poll(&fd, 1, left < CLOSE_STALL_MS ? (int)left : CLOSE_STALL_MS) == 0) break;
        }
        /* From here every send fails at once (send_callback), and with the
         * socket shut every read does too: closing a channel still open -
         * the shell after a stop, a forward, one whose close the server
         * never answered - sends nothing and waits for nothing, so the frees
         * below finish. In non-blocking mode an EAGAIN from
         * libssh2_session_free would leak the session; that cannot happen
         * now, but it is retried a few times rather than trusted. */
        s->send_error = EPIPE;
        shutdown(s->socket_fd, SHUT_RDWR);
        for (size_t i = 0; i < s->channel_count; i++) {
            term_channel *c = s->channels[i];
            if (!c->channel) continue;
            for (int j = 0; j < 4 && libssh2_channel_free(c->channel) == LIBSSH2_ERROR_EAGAIN; j++) {}
            c->channel = NULL;
        }
        for (int i = 0; i < 4 && libssh2_session_free(s->ssh) == LIBSSH2_ERROR_EAGAIN; i++) {}
        s->ssh = NULL;
    }
    if (s->socket_fd >= 0) {
        close(s->socket_fd);
        s->socket_fd = -1;
    }
    free(s->send_queue);
    s->send_queue = NULL;
    s->send_offset = s->send_length = s->send_capacity = 0;
}

mr_ssh_status mr_ssh_session_run(mr_ssh_session *s) {
    if (!s) return MR_SSH_ERROR_INVALID_ARGUMENT;
    pthread_mutex_lock(&s->lock);
    if (s->run_started) {
        pthread_mutex_unlock(&s->lock);
        return MR_SSH_ERROR_INVALID_STATE;
    }
    s->run_started = 1;
    s->running = 1;
    s->run_thread = pthread_self();
    pthread_mutex_unlock(&s->lock);

    mr_ssh_failure failure = MR_SSH_FAILURE_NONE;
    int32_t detail = 0;
    report_state(s, MR_SSH_STATE_CONNECTING, MR_SSH_FAILURE_NONE, 0);

    if (stop_requested(s)) {
        failure = MR_SSH_FAILURE_CANCELLED;
        goto failed;
    }
    if (connect_socket(s, &failure, &detail) != 0) goto failed;

    s->ssh = libssh2_session_init_ex(wiping_alloc, wiping_free, wiping_realloc, s);
    if (!s->ssh || set_preferences(s->ssh) != 0) {
        failure = MR_SSH_FAILURE_INTERNAL;
        goto failed;
    }
    libssh2_session_set_blocking(s->ssh, 0);
    libssh2_session_callback_set2(s->ssh, LIBSSH2_CALLBACK_SEND, (libssh2_cb_generic *)send_callback);
    libssh2_session_callback_set2(s->ssh, LIBSSH2_CALLBACK_RECV, (libssh2_cb_generic *)recv_callback);

    {
        int rc;
        int64_t deadline = now_ms() + s->connect_timeout_ms;
        SSH_RETRY(s, rc, deadline, libssh2_session_handshake(s->ssh, s->socket_fd));
        if (rc != 0) {
            if (stop_requested(s)) failure = MR_SSH_FAILURE_CANCELLED;
            else if (rc == LIBSSH2_ERROR_EAGAIN) failure = MR_SSH_FAILURE_TIMEOUT;
            else failure = failure_for_libssh2(rc);
            detail = rc;
            goto failed;
        }
    }

    {
        size_t length = 0;
        int type = 0;
        const char *blob = libssh2_session_hostkey(s->ssh, &length, &type);
        mr_ssh_host_key_type key_type = host_key_type(type);
        if (!blob || length == 0 || key_type == MR_SSH_HOST_KEY_UNKNOWN) {
            failure = MR_SSH_FAILURE_NEGOTIATION;
            goto failed;
        }
        mr_ssh_host_key key = {
            .type = key_type,
            .type_name = host_key_name(key_type),
            .blob = (const uint8_t *)blob,
            .blob_length = length,
        };
        uint64_t id = open_challenge(s, CHALLENGE_HOST_KEY, 0);
        s->callbacks.on_host_key(s->context, id, &key);
        challenge_answer answer;
        if (await_challenge(s, &answer) != 0) {
            failure = stop_requested(s) ? MR_SSH_FAILURE_CANCELLED : MR_SSH_FAILURE_TIMEOUT;
            goto failed;
        }
        int accepted = !answer.cancelled && answer.decision == MR_SSH_HOST_KEY_ACCEPT;
        clear_answer(&answer);
        if (!accepted) {
            failure = MR_SSH_FAILURE_HOST_KEY_REJECTED;
            goto failed;
        }
    }

    report_state(s, MR_SSH_STATE_AUTHENTICATING, MR_SSH_FAILURE_NONE, 0);
    if (authenticate(s, &failure, &detail) != 0) goto failed;
    {
        /* The first shell is opened here, so a refusal fails the session as
         * it always has; with defer_shell there is none yet. */
        pthread_mutex_lock(&s->lock);
        term_channel *first = s->channel_count && s->channels[0]->id == 0 ? s->channels[0] : NULL;
        pthread_mutex_unlock(&s->lock);
        if (first) {
            s->had_shell = 1;
            int rc = open_term_channel(s, first);
            if (rc != 0) {
                failure = stop_requested(s) ? MR_SSH_FAILURE_CANCELLED : MR_SSH_FAILURE_CHANNEL;
                detail = rc;
                goto failed;
            }
            pthread_mutex_lock(&s->lock);
            first->phase = PHASE_OPEN;
            pthread_mutex_unlock(&s->lock);
        }
        report_state(s, MR_SSH_STATE_CONNECTED, MR_SSH_FAILURE_NONE, 0);
        if (first) report_channel(s, first, MR_SSH_CHANNEL_OPEN, 0);
    }
    run_shell(s);
    goto done;

failed:
    if (failure == MR_SSH_FAILURE_CANCELLED) {
        report_state(s, MR_SSH_STATE_CLOSED, MR_SSH_FAILURE_CANCELLED, -1);
    } else {
        report_state(s, MR_SSH_STATE_FAILED, failure, detail);
    }
done:
    /* Streams still waiting: none will be carried now. The forwarder closed
     * those it had. */
    pthread_mutex_lock(&s->lock);
    s->streams_closed = 1;
    close_pending_streams(s);
    pthread_mutex_unlock(&s->lock);
    close_connection(s);
    pthread_mutex_lock(&s->lock);
    s->running = 0;
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->lock);
    return MR_SSH_STATUS_OK;
}
