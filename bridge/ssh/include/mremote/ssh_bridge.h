#ifndef MREMOTE_SSH_BRIDGE_H
#define MREMOTE_SSH_BRIDGE_H

/*
 * The C ABI over libssh2 (docs/ssh-design.md section 6.1).
 *
 * One mr_ssh_session is one connection. It opens one interactive shell, and
 * from ABI 4 more channels on the same connection: shells (tabs and panes)
 * and commands run without a terminal (exec). libssh2
 * itself is touched only by the thread that calls mr_ssh_session_run; every
 * other function here is safe from any thread and only queues work for it.
 *
 * Callbacks run on the run thread, one at a time, and never after
 * mr_ssh_session_run has returned. Every pointer a callback receives is valid
 * only until it returns: copy what you keep.
 *
 * A challenge (host key, authentication, keyboard-interactive) blocks the run
 * thread until it is answered with the matching challenge ID, cancelled, or
 * the session is stopped. An answer is accepted once; a second answer, or an
 * answer to a challenge that is no longer pending, returns
 * MR_SSH_ERROR_STALE_CHALLENGE.
 *
 * Raw-pointer lifetime stays with the caller: the caller must stop issuing
 * calls before mr_ssh_session_destroy, as the RDP bridge requires.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ABI 2: local port forwards. ABI 3: a SOCKS5 proxy. ABI 4: more channels on
 * the connection. ABI 5: streams through the connection, and a connection
 * over one (ProxyJump). ABI 6: a sign-in at the SOCKS5 proxy (RFC 1929). */
#define MR_SSH_BRIDGE_ABI_VERSION 6u
#define MR_SSH_DEFAULT_PORT 22u
#define MR_SSH_MAX_HOST_BYTES 1024u
#define MR_SSH_MAX_USERNAME_BYTES 1024u
#define MR_SSH_MAX_TERM_BYTES 64u
#define MR_SSH_MAX_SECRET_BYTES (64u * 1024u)
#define MR_SSH_MAX_PASSPHRASE_BYTES 4096u
#define MR_SSH_MAX_KBD_PROMPTS 16u
#define MR_SSH_MAX_KBD_ANSWER_BYTES 4096u
/* Keystrokes and pastes waiting for the network. Past this, writes are
 * refused rather than buffered without bound. */
#define MR_SSH_MAX_INPUT_QUEUE_BYTES (1024u * 1024u)
#define MR_SSH_MIN_TERMINAL_DIMENSION 1u
#define MR_SSH_MAX_TERMINAL_DIMENSION 4096u
#define MR_SSH_DEFAULT_CONNECT_TIMEOUT_MS 15000u
/* How long a challenge may wait for the user. The server's own login grace
 * time is usually shorter. */
#define MR_SSH_CHALLENGE_TIMEOUT_MS (5u * 60u * 1000u)
/* ABI 2. */
#define MR_SSH_MAX_FORWARDS 16u
/* Connections through all forwards at once; more wait in the listen queue. */
#define MR_SSH_MAX_TUNNELS 64u
/* ABI 3. A SOCKS5 domain name is at most 255 bytes (RFC 1928): through a
 * proxy, host is too. */
#define MR_SSH_MAX_PROXY_HOST_BYTES 255u
/* ABI 4. Shells and commands open at once, the first shell included. */
#define MR_SSH_MAX_CHANNELS 16u
#define MR_SSH_MAX_COMMAND_BYTES (16u * 1024u)
/* ABI 5. Streams waiting for the session to carry them. */
#define MR_SSH_MAX_PENDING_STREAMS 8u

typedef struct mr_ssh_session mr_ssh_session;
typedef int32_t mr_ssh_status;

enum {
    MR_SSH_STATUS_OK = 0,
    MR_SSH_ERROR_INVALID_ARGUMENT = -1,
    MR_SSH_ERROR_OUT_OF_MEMORY = -2,
    MR_SSH_ERROR_INVALID_STATE = -3,
    MR_SSH_ERROR_STOPPED = -4,
    MR_SSH_ERROR_STALE_CHALLENGE = -5,
    MR_SSH_ERROR_QUEUE_FULL = -6
};

typedef uint32_t mr_ssh_state;
enum {
    MR_SSH_STATE_CONNECTING = 1,
    /* The server's identity is settled; signing in. */
    MR_SSH_STATE_AUTHENTICATING = 2,
    /* The shell is open; with defer_shell, signed in. */
    MR_SSH_STATE_CONNECTED = 3,
    /* Ended without a fault: the last shell exited or was closed, the server
     * closed it, or the caller stopped the session (error
     * MR_SSH_FAILURE_CANCELLED). detail is the shell's exit status, or -1
     * when there is none. */
    MR_SSH_STATE_CLOSED = 4,
    /* Ended by a fault. error says which; detail is the libssh2 error code or
     * errno behind it, for diagnostics only. */
    MR_SSH_STATE_FAILED = 5
};

typedef uint32_t mr_ssh_failure;
enum {
    MR_SSH_FAILURE_NONE = 0,
    MR_SSH_FAILURE_NAME_RESOLUTION = 1,
    MR_SSH_FAILURE_REFUSED = 2,
    MR_SSH_FAILURE_UNREACHABLE = 3,
    MR_SSH_FAILURE_TIMEOUT = 4,
    /* No key exchange, cipher, MAC or host key algorithm both sides allow. */
    MR_SSH_FAILURE_NEGOTIATION = 5,
    MR_SSH_FAILURE_HOST_KEY_REJECTED = 6,
    MR_SSH_FAILURE_AUTHENTICATION = 7,
    /* The server refused the session channel, the PTY or the shell. */
    MR_SSH_FAILURE_CHANNEL = 8,
    MR_SSH_FAILURE_PROTOCOL = 9,
    /* The connection dropped after it was established. */
    MR_SSH_FAILURE_DISCONNECTED = 10,
    MR_SSH_FAILURE_CANCELLED = 11,
    MR_SSH_FAILURE_INTERNAL = 12,
    /* ABI 3. The proxy could not be reached: its name did not resolve, or it
     * refused or did not answer the connection. detail is the errno (or the
     * getaddrinfo error). */
    MR_SSH_FAILURE_PROXY_UNREACHABLE = 13,
    /* ABI 3. The proxy answered but would not carry the connection: it wants
     * a sign-in, refused by its rules, or spoke something else than SOCKS5.
     * detail is the SOCKS reply code, 0xFF for no acceptable sign-in method,
     * 0xFE for a refused user name and password,
     * or -1 for a malformed reply. A proxy that reports the destination
     * unreachable, refused or timed out gives UNREACHABLE, REFUSED or TIMEOUT
     * instead, with the reply code as detail. */
    MR_SSH_FAILURE_PROXY = 14
};

/* Sign-in methods, as a bit set. */
typedef uint32_t mr_ssh_auth_method;
enum {
    MR_SSH_AUTH_PUBLICKEY = 1u << 0,
    MR_SSH_AUTH_KEYBOARD_INTERACTIVE = 1u << 1,
    MR_SSH_AUTH_PASSWORD = 1u << 2
};

/* ABI 3. */
typedef uint32_t mr_ssh_proxy_type;
enum {
    MR_SSH_PROXY_NONE = 0,
    /* RFC 1928, CONNECT, without a sign-in. */
    MR_SSH_PROXY_SOCKS5 = 1
};

/* ABI 4. What a channel runs. */
typedef uint32_t mr_ssh_channel_kind;
enum {
    /* A PTY and the user's shell, as the first one. */
    MR_SSH_CHANNEL_SHELL = 1,
    /* `ssh host command`: no PTY, stdout and stderr merged. Does not keep the
     * session open: only shells do. */
    MR_SSH_CHANNEL_EXEC = 2
};

/* ABI 4. A channel's life, after mr_ssh_session_open_channel. */
typedef uint32_t mr_ssh_channel_state;
enum {
    MR_SSH_CHANNEL_OPEN = 1,
    /* It ended: the program exited (detail is its exit status, or -1), the
     * server closed it, or the caller did. Last for the channel. */
    MR_SSH_CHANNEL_CLOSED = 2,
    /* The server refused it. detail is the libssh2 error code. Last. */
    MR_SSH_CHANNEL_FAILED = 3
};

typedef struct {
    uint32_t struct_size;
    mr_ssh_channel_kind kind;
    /* EXEC: the command line, copied. NULL for SHELL. */
    const char *command;
    /* SHELL: the terminal's size, as in mr_ssh_config. */
    uint16_t columns;
    uint16_t rows;
    uint16_t pixel_width;
    uint16_t pixel_height;
} mr_ssh_channel_config;

/* ABI 2: `ssh -L local_port:remote_host:remote_port`. The listener is on
 * 127.0.0.1 only, and exists while the shell is open. */
typedef struct {
    uint16_t local_port;
    const char *remote_host;
    uint16_t remote_port;
} mr_ssh_forward;

typedef struct {
    uint32_t struct_size;
    /* Copied during create. host is a name or an IP literal, without
     * brackets. */
    const char *host;
    uint16_t port;
    const char *username;
    /* TERM, e.g. "xterm-256color". */
    const char *term;
    uint16_t columns;
    uint16_t rows;
    uint16_t pixel_width;
    uint16_t pixel_height;
    /* 0 turns keepalive off. */
    uint32_t keepalive_seconds;
    /* Bounds the name lookup and the TCP connect together, then the SSH
     * handshake. 0 means MR_SSH_DEFAULT_CONNECT_TIMEOUT_MS. */
    uint32_t connect_timeout_ms;
    /* ABI 2. Copied during create; NULL/0 for none. */
    const mr_ssh_forward *forwards;
    size_t forward_count;
    /* ABI 3. The connection goes through this proxy, which resolves host
     * itself: the device never looks the name up. proxy_host is a name or an
     * IP literal without brackets, NULL with MR_SSH_PROXY_NONE; port 0 is
     * 1080. The lookup and connect to the proxy and its handshake share
     * connect_timeout_ms. */
    mr_ssh_proxy_type proxy_type;
    const char *proxy_host;
    uint16_t proxy_port;
    /* A sign-in at the proxy (RFC 1929): both or neither, 1-255 bytes each,
     * only with MR_SSH_PROXY_SOCKS5. A refused sign-in fails with
     * MR_SSH_FAILURE_PROXY, detail 0xFE. (Reserved and NULL before ABI 6.) */
    const char *proxy_username;
    const char *proxy_password;
    /* ABI 4. Nonzero: no shell once signed in. The session waits, CONNECTED,
     * for mr_ssh_session_open_channel - say after an exec has looked at what
     * the host runs - and ends when its last shell does. */
    int32_t defer_shell;
    /* ABI 5. Nonzero: the connection is transport_fd, already open - a
     * stream from mr_ssh_session_open_stream on the jump host's session -
     * and host is not looked up or connected to (it still names the server,
     * for the caller's host key check). No proxy then. The session takes the
     * descriptor over once create succeeds, run or not; on a failed create
     * it stays the caller's. */
    int32_t use_transport;
    int32_t transport_fd;
} mr_ssh_config;

typedef uint32_t mr_ssh_host_key_type;
enum {
    MR_SSH_HOST_KEY_UNKNOWN = 0,
    MR_SSH_HOST_KEY_RSA = 1,
    MR_SSH_HOST_KEY_ECDSA_256 = 2,
    MR_SSH_HOST_KEY_ECDSA_384 = 3,
    MR_SSH_HOST_KEY_ECDSA_521 = 4,
    MR_SSH_HOST_KEY_ED25519 = 5
};

typedef struct {
    mr_ssh_host_key_type type;
    /* The SSH wire name, e.g. "ssh-ed25519". NUL-terminated. */
    const char *type_name;
    /* The public key blob as sent by the server. The caller hashes it. */
    const uint8_t *blob;
    size_t blob_length;
} mr_ssh_host_key;

typedef uint32_t mr_ssh_host_key_decision;
enum {
    MR_SSH_HOST_KEY_REJECT = 0,
    MR_SSH_HOST_KEY_ACCEPT = 1
};

typedef struct {
    /* What the server offers, limited to what this bridge supports. */
    mr_ssh_auth_method offered;
    /* 1 for the first request, counting up. */
    uint32_t attempt;
    /* The method the previous answer used, if the server refused it; 0 on
     * the first request. */
    mr_ssh_auth_method rejected;
} mr_ssh_auth_request;

typedef struct {
    /* Exactly one method. 0 cancels the sign-in. */
    mr_ssh_auth_method method;
    /* PASSWORD: the password. PUBLICKEY: the private key file's contents
     * (OpenSSH or PEM). Unused for KEYBOARD_INTERACTIVE. Copied, and wiped
     * after use. */
    const uint8_t *secret;
    size_t secret_length;
    /* PUBLICKEY only; NULL/0 for an unencrypted key. */
    const uint8_t *passphrase;
    size_t passphrase_length;
} mr_ssh_auth_answer;

typedef struct {
    const uint8_t *text;
    size_t length;
    /* Nonzero when the answer may be shown as typed. */
    int32_t echo;
} mr_ssh_kbd_prompt;

typedef struct {
    const uint8_t *name;
    size_t name_length;
    const uint8_t *instruction;
    size_t instruction_length;
    const mr_ssh_kbd_prompt *prompts;
    size_t prompt_count;
} mr_ssh_kbd_request;

typedef struct {
    void (*on_state)(void *context, mr_ssh_state state, mr_ssh_failure failure, int32_t detail);
    void (*on_host_key)(void *context, uint64_t challenge_id, const mr_ssh_host_key *key);
    void (*on_auth_request)(void *context, uint64_t challenge_id, const mr_ssh_auth_request *request);
    /* May arrive with prompt_count 0 (an instruction only); answer it with
     * no answers. */
    void (*on_keyboard_interactive)(void *context, uint64_t challenge_id, const mr_ssh_kbd_request *request);
    /* The first shell's output, stdout and stderr merged. Returns how many
     * bytes were taken. Fewer than length pauses reading - the server stops
     * once its window fills - until mr_ssh_session_resume_output. Not called
     * when on_channel_output is set, which then gets channel 0's too. */
    size_t (*on_output)(void *context, const uint8_t *bytes, size_t length);
    /* ABI 2, optional. Once per forward when the shell opens: error is 0
     * when it listens, else the errno (EADDRINUSE: the port is taken). */
    void (*on_forward)(void *context, size_t index, int32_t error);
    /* ABI 4, both required to open channels. A channel's output, as
     * on_output; channel 0 is the first shell. Fewer bytes taken pauses that
     * channel alone, until mr_ssh_channel_resume_output. */
    size_t (*on_channel_output)(void *context, uint32_t channel_id, const uint8_t *bytes, size_t length);
    /* A channel opened, ended or was refused. The first shell's state is
     * reported here too, as channel 0, besides on_state. */
    void (*on_channel_state)(void *context, uint32_t channel_id, mr_ssh_channel_state state, int32_t detail);
} mr_ssh_callbacks;

uint32_t mr_ssh_bridge_abi_version(void);

/* Copies config and callbacks. on_state, on_host_key, on_auth_request and
 * on_output (or on_channel_output) are required. */
mr_ssh_status mr_ssh_session_create(
    const mr_ssh_config *config,
    const mr_ssh_callbacks *callbacks,
    void *context,
    mr_ssh_session **out_session);

/* Connects, signs in, runs the shell, and returns when the session has ended
 * (after the final on_state). Once per session. */
mr_ssh_status mr_ssh_session_run(mr_ssh_session *session);

mr_ssh_status mr_ssh_session_answer_host_key(
    mr_ssh_session *session, uint64_t challenge_id, mr_ssh_host_key_decision decision);
mr_ssh_status mr_ssh_session_answer_auth(
    mr_ssh_session *session, uint64_t challenge_id, const mr_ssh_auth_answer *answer);
/* answers[i] has lengths[i] bytes; count must equal the prompt count. */
mr_ssh_status mr_ssh_session_answer_keyboard_interactive(
    mr_ssh_session *session, uint64_t challenge_id,
    const uint8_t *const *answers, const size_t *lengths, size_t count);
/* Rejects a host key, or abandons the sign-in. */
mr_ssh_status mr_ssh_session_cancel_challenge(mr_ssh_session *session, uint64_t challenge_id);

/* Queues bytes for the first shell, in order. MR_SSH_ERROR_QUEUE_FULL takes
 * none of them. */
mr_ssh_status mr_ssh_session_write(mr_ssh_session *session, const uint8_t *bytes, size_t length);
mr_ssh_status mr_ssh_session_resize(
    mr_ssh_session *session, uint16_t columns, uint16_t rows,
    uint16_t pixel_width, uint16_t pixel_height);
/* After on_output took fewer bytes than offered. */
mr_ssh_status mr_ssh_session_resume_output(mr_ssh_session *session);

/* ABI 4. Queues a channel to open on the connection: at once when connected,
 * else once signed in. *out_id names it from here on (never 0, which is the
 * first shell). Its on_channel_state OPEN comes first, then its output; or
 * FAILED. MR_SSH_ERROR_QUEUE_FULL: MR_SSH_MAX_CHANNELS are open. */
mr_ssh_status mr_ssh_session_open_channel(
    mr_ssh_session *session, const mr_ssh_channel_config *config, uint32_t *out_id);
/* The same as the first shell's, for any channel. A channel that has ended,
 * or never was, returns MR_SSH_ERROR_INVALID_ARGUMENT. Input queued before
 * OPEN is sent once it is. */
mr_ssh_status mr_ssh_channel_write(mr_ssh_session *session, uint32_t channel_id, const uint8_t *bytes, size_t length);
mr_ssh_status mr_ssh_channel_resize(
    mr_ssh_session *session, uint32_t channel_id, uint16_t columns, uint16_t rows,
    uint16_t pixel_width, uint16_t pixel_height);
mr_ssh_status mr_ssh_channel_resume_output(mr_ssh_session *session, uint32_t channel_id);
/* Closes a channel, as a closed tab: its program gets a hang-up. Its CLOSED
 * follows. Closing the last shell ends the session. */
mr_ssh_status mr_ssh_channel_close(mr_ssh_session *session, uint32_t channel_id);
/* ABI 5. `ssh -W host:port` through this session: *out_fd is one end of a
 * socket pair, the caller's to read, write and close; the session carries
 * the other end over a direct-tcpip channel to host:port, once connected.
 * The far end refusing, the channel or the session ending, close the
 * session's end: the caller reads EOF. Hand *out_fd to another session's
 * transport_fd to reach a host only this one can (ProxyJump).
 * MR_SSH_ERROR_QUEUE_FULL: MR_SSH_MAX_PENDING_STREAMS wait already;
 * MR_SSH_ERROR_STOPPED: the session is ending or over. */
mr_ssh_status mr_ssh_session_open_stream(
    mr_ssh_session *session, const char *host, uint16_t port, int32_t *out_fd);
/* Idempotent. Wakes a pending challenge, a name lookup and the I/O wait. */
mr_ssh_status mr_ssh_session_request_stop(mr_ssh_session *session);

/* Stops the session, waits for run to return, and frees it. Not from the run
 * thread or a callback. */
mr_ssh_status mr_ssh_session_destroy(mr_ssh_session *session);

#ifdef __cplusplus
}
#endif

#endif
