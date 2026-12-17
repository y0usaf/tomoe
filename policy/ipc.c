#include "ipc.h"

#include "desktop-session.h"
#include "json.h"
#include "sidecar.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "wayland.h"

enum {
    IPC_FRAME_LIMIT = 1024 * 1024,
    IPC_CLIENT_LIMIT = 128,
    IPC_IO_QUOTA = 16 * 1024,
    IPC_REQUEST_QUOTA = 16,
    IPC_ACCEPT_QUOTA = 8,
    IPC_SERVE_MS = 8,
    IPC_ERROR_CHARACTERS = 4096
};

struct ipc_client {
    uint32_t core_watch;
    struct wl_list link;
    struct ipc_server *server;
    struct loop_source *watch;
    int fd;
    char *session;
    char *in;
    size_t in_length, in_capacity, in_start, in_scan;
    char *out;
    size_t out_length, out_capacity, out_offset;
    char **events;
    size_t event_count;
    bool readable, writable, subscribed, read_eof, hangup, dead, killed;
};

struct ipc_screencast {
    struct wl_list link;
    struct ipc_client *client;
    uint64_t token;
    uint64_t id;
};

struct ipc_server {
    struct tomoe *server;
    struct wl_list link;
    struct wl_list clients;
    struct wl_list screencasts;
    struct loop_source *watch;
    char *path;
    int fd;
    bool readable;
    bool read_only;
    bool screencast_active;
    uint64_t screencast_early_token;
    char *screencast_early_reply;
};

static struct wl_list ipc_servers = { &ipc_servers, &ipc_servers };
static bool ipc_request_read_only;
static const char *ipc_request_session;
static bool ipc_read_only_defined;
static bool ipc_session_defined;

static void ipc_log(const char *message) {
    fprintf(stderr, "tomoe: JSON IPC %s\n", message);
}

static lisp_value prim_ipc_read_only(int argc, lisp_value *argv) {
    return lisp_bool(ipc_request_read_only);
}

static lisp_value prim_ipc_session(int argc, lisp_value *argv) {
    return ipc_request_session ? lisp_cstring(ipc_request_session) : lisp_nil();
}

static bool ipc_session_method(const char *method, size_t length) {
    static const char *const methods[] = {
        "version", "windows", "outputs", "view", "commands", "bindings", "lease_status",
        "cursor", "subscribe"
    };
    for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); i++) {
        size_t size = strlen(methods[i]);
        if (size == length && !memcmp(methods[i], method, length)) return true;
    }
    return false;
}

static bool ipc_input_event(const char *name) {
    return !strcmp(name, "key") || !strcmp(name, "pointer_motion") ||
        !strcmp(name, "pointer_button");
}

static bool ipc_client_wants_input(const struct ipc_client *client) {
    if (!client->subscribed || client->dead) return false;
    if (!client->event_count) return true;
    for (size_t i = 0; i < client->event_count; i++)
        if (ipc_input_event(client->events[i])) return true;
    return false;
}

static void ipc_sync_input_stream(void) {
    static bool enabled;
    bool wanted = false;
    struct ipc_server *server;
    wl_list_for_each(server, &ipc_servers, link) {
        struct ipc_client *client;
        wl_list_for_each(client, &server->clients, link)
            if (ipc_client_wants_input(client)) {
                wanted = true;
                break;
            }
        if (wanted) break;
    }
    if (wanted) {
        enabled = true;
        return;
    }
    if (!enabled) return;
    enabled = false;
    lisp_value argument = lisp_int(0), result = lisp_nil();
    char error[256];
    if (core_call(TPL_PRIM_INPUT_STREAM, 1, &argument, &result, error, sizeof(error)))
        ipc_log(error);
}

static void ipc_update_watch(struct ipc_client *client) {
    uint32_t mask = WL_EVENT_READABLE;
    if (client->out_offset < client->out_length) mask |= WL_EVENT_WRITABLE;
    loop_update_fd(client->watch, mask);
}

static void ipc_release_session(struct ipc_client *client) {
    char *session = client->session;
    if (!session) return;
    client->session = NULL;
    lisp_value args[5] = {
        lisp_nil(), lisp_int(0), lisp_cstring(session), lisp_nil(),
        lisp_cstring("session")
    };
    lisp_value result = lisp_nil();
    char error[256];
    if (core_call(TPL_PRIM_AGENT_UNLEASE, 5, args, &result, error, sizeof(error))) {
        char message[320];
        snprintf(message, sizeof(message), "cannot release leases of session %s (%s)",
            session, error);
        ipc_log(message);
    }
    lisp_value ai_args[1] = { lisp_cstring(session) };
    if (core_call(TPL_PRIM_AGENT_AI_CLEAR, 1, ai_args, &result, error, sizeof(error))) {
        char message[320];
        snprintf(message, sizeof(message), "cannot clear seat-ai of session %s (%s)",
            session, error);
        ipc_log(message);
    }
    lisp_value session_value = lisp_cstring(session);
    char release_error[512];
    policy_hook_begin(true);
    if (policy_call(POLICY_HOOK_SESSION, 1, &session_value, &result, release_error,
            sizeof(release_error))) {
        char message[600];
        snprintf(message, sizeof(message), "cannot release mounts of session %s (%s)",
            session, release_error);
        ipc_log(message);
    }
    policy_hook_end_keep();
    free(session);
}

static void ipc_kill(struct ipc_client *client) {
    client->dead = true;
    if (client->killed) return;
    client->killed = true;
    ipc_release_session(client);
    core_unwatch_fd(client->core_watch);
    client->core_watch = 0;
    if (client->server) {
        struct ipc_screencast *pending, *next;
        wl_list_for_each_safe(pending, next, &client->server->screencasts, link) {
            if (pending->client != client) continue;
            wl_list_remove(&pending->link);
            free(pending);
        }
    }
    if (client->watch) loop_remove(client->watch);
    client->watch = NULL;
    if (client->fd >= 0) close(client->fd);
    client->fd = -1;
    free(client->in);
    free(client->out);
    for (size_t i = 0; i < client->event_count; i++) free(client->events[i]);
    free(client->events);
    client->in = client->out = NULL;
    client->events = NULL;
    client->event_count = 0;
    ipc_sync_input_stream();
}

static void ipc_reap(struct ipc_client *client) {
    ipc_kill(client);
    wl_list_remove(&client->link);
    free(client);
}

static void ipc_ready(void *data, int fd, uint32_t mask) {
    struct ipc_client *client = data;
    (void)fd;
    if (mask & WL_EVENT_READABLE) client->readable = true;
    if (mask & WL_EVENT_WRITABLE) client->writable = true;
    if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) { client->read_eof = true; client->hangup = true; }
}

static void ipc_server_ready(void *data, int fd, uint32_t mask) {
    struct ipc_server *server = data;
    (void)fd;
    if (mask & WL_EVENT_READABLE) server->readable = true;
}

static bool ipc_queue(struct ipc_client *client, const char *data, size_t length) {
    if (client->dead) return false;
    if (client->out_length - client->out_offset + length > IPC_FRAME_LIMIT) {
        ipc_log("dropping a client whose output backlog exceeds 1 MiB");
        client->dead = true;
        return false;
    }
    if (client->out_offset && client->out_offset == client->out_length) {
        client->out_length = client->out_offset = 0;
    } else if (client->out_offset > IPC_FRAME_LIMIT) {
        memmove(client->out, client->out + client->out_offset,
            client->out_length - client->out_offset);
        client->out_length -= client->out_offset;
        client->out_offset = 0;
    }
    if (client->out_length + length > client->out_capacity) {
        size_t capacity = client->out_capacity ? client->out_capacity : 4096;
        while (capacity < client->out_length + length) capacity *= 2;
        char *buffer = realloc(client->out, capacity);
        if (!buffer) {
            client->dead = true;
            return false;
        }
        client->out = buffer;
        client->out_capacity = capacity;
    }
    memcpy(client->out + client->out_length, data, length);
    client->out_length += length;
    ipc_update_watch(client);
    return true;
}

static size_t ipc_flush(struct ipc_client *client, size_t quota) {
    size_t written = 0;
    while (!client->dead && client->out_offset < client->out_length && written < quota) {
        size_t available = client->out_length - client->out_offset;
        size_t wanted = available < quota - written ? available : quota - written;
        ssize_t count = write(client->fd, client->out + client->out_offset, wanted);
        if (count < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            ipc_kill(client);
            return written;
        }
        if (!count) {
            ipc_kill(client);
            return written;
        }
        written += (size_t)count;
        client->out_offset += (size_t)count;
    }
    if (client->out_offset == client->out_length) {
        client->out_length = client->out_offset = 0;
        if (!client->dead) ipc_update_watch(client);
    }
    return written;
}

static bool ipc_blank(const char *text, size_t length) {
    for (size_t i = 0; i < length; i++) {
        char c = text[i];
        if (c != '\t' && c != '\n' && c != '\v' && c != '\f' && c != '\r' && c != ' ') return false;
    }
    return true;
}

static void ipc_set_subscription_events(struct ipc_client *client, lisp_value params) {
    lisp_value events = lisp_nil();
    if (!json_objectp(params) || !json_has(params, "events", &events)) return;
    if (!json_arrayp(events)) return;
    lisp_value items = json_second(events);
    size_t count = 0;
    for (lisp_value tail = items; lisp_consp(tail); tail = lisp_cdr(tail)) count++;
    if (!count) return;
    client->events = calloc(count, sizeof(*client->events));
    if (!client->events) return;
    for (lisp_value tail = items; lisp_consp(tail); tail = lisp_cdr(tail)) {
        size_t name_length = 0;
        const char *name = lisp_get_string(lisp_car(tail), &name_length);
        if (!name) continue;
        char *copy = malloc(name_length + 1);
        if (!copy) continue;
        memcpy(copy, name, name_length);
        copy[name_length] = '\0';
        client->events[client->event_count++] = copy;
    }
}

static void ipc_apply_subscription(struct ipc_client *client, lisp_value result) {
    for (size_t i = 0; i < client->event_count; i++) free(client->events[i]);
    free(client->events);
    client->events = NULL;
    client->event_count = 0;
    client->subscribed = true;
    lisp_value events = json_get(result, "events");
    size_t length = 0;
    if (lisp_get_string(events, &length)) return;
    if (!json_arrayp(events)) return;
    lisp_value items = json_second(events);
    size_t count = 0;
    for (lisp_value tail = items; lisp_consp(tail); tail = lisp_cdr(tail)) count++;
    if (!count) return;
    client->events = calloc(count, sizeof(*client->events));
    if (!client->events) return;
    for (lisp_value tail = items; lisp_consp(tail); tail = lisp_cdr(tail)) {
        size_t name_length = 0;
        const char *name = lisp_get_string(lisp_car(tail), &name_length);
        if (!name) continue;
        char *copy = malloc(name_length + 1);
        if (!copy) continue;
        memcpy(copy, name, name_length);
        copy[name_length] = '\0';
        client->events[client->event_count++] = copy;
    }
}

static void ipc_reply(struct ipc_client *client, lisp_value id, lisp_value result) {
    const char *keys[2] = { "id", "result" };
    lisp_value values[2] = { id, result };
    lisp_value reply = json_build_object(2, keys, values);
    char error[256];
    char *text = json_write(reply, false, error, sizeof(error));
    if (!text) {
        ipc_log("cannot serialize a reply");
        return;
    }
    size_t length = strlen(text);
    if (!ipc_queue(client, text, length) || !ipc_queue(client, "\n", 1)) {
        free(text);
        return;
    }
    free(text);
}

static const char *ipc_error_split(const char *message, size_t *skip) {
    static const char *const codes[] = {
        "not_leased", "lease_paused", "unknown_method", "window_gone"
    };
    *skip = 0;
    if (!message) return NULL;
    for (size_t i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) {
        size_t length = strlen(codes[i]);
        if (strncmp(message, codes[i], length)) continue;
        if (message[length] != ':' && message[length] != ' ') continue;
        size_t consumed = length;
        if (message[consumed] == ':') consumed++;
        if (message[consumed] == ' ') consumed++;
        *skip = consumed;
        return codes[i];
    }
    return NULL;
}

static void ipc_error_reply(struct ipc_client *client, lisp_value id, const char *message) {
    size_t skip = 0;
    const char *code = ipc_error_split(message, &skip);
    const char *detail = message ? message + skip : "request failed";
    if (!*detail) detail = message ? message : "request failed";
    char buffer[4097];
    snprintf(buffer, sizeof(buffer), "%.*s", 4096, detail);
    const char *keys[3] = { "id", "error", "code" };
    lisp_value values[3] = { id, lisp_cstring(buffer),
        code ? lisp_cstring(code) : lisp_nil() };
    lisp_value reply = json_build_object(code ? 3 : 2, keys, values);
    char error[256];
    char *text = json_write(reply, false, error, sizeof(error));
    if (!text) {
        ipc_log("cannot serialize an error reply");
        return;
    }
    size_t length = strlen(text);
    if (ipc_queue(client, text, length)) ipc_queue(client, "\n", 1);
    free(text);
}

static void ipc_agent_session(struct ipc_client *client, bool has_id, lisp_value id,
        lisp_value params) {
    if (params && !lisp_nilp(params) && !json_objectp(params)) {
        if (has_id) ipc_error_reply(client, id, "agent_session takes an object.");
        return;
    }
    const char *requested = NULL;
    size_t requested_length = 0;
    if (json_objectp(params)) {
        lisp_value value = lisp_nil();
        bool found = json_has(params, "session", &value);
        if (!found) found = json_has(params, "owner", &value);
        if (found) {
            if (!lisp_stringp(value)) {
                if (has_id) ipc_error_reply(client, id, "agent_session session must be a string.");
                return;
            }
            requested = lisp_get_string(value, &requested_length);
            if (!requested || !requested_length || requested_length >= 64) {
                if (has_id)
                    ipc_error_reply(client, id, "agent_session session must be 1 to 63 characters.");
                return;
            }
        }
    }
    char token[64];
    if (requested) {
        memcpy(token, requested, requested_length);
        token[requested_length] = 0;
    } else {
        static unsigned long long sequence;
        for (;;) {
            snprintf(token, sizeof(token), "s%d-%llu", (int)getpid(), ++sequence);
            bool used = false;
            if (client->server) {
                struct ipc_client *other;
                wl_list_for_each(other, &client->server->clients, link)
                    if (other != client && other->session && !strcmp(other->session, token))
                        used = true;
            }
            if (!used) break;
        }
    }
    if (client->session) {
        if (strcmp(client->session, token)) {
            if (has_id)
                ipc_error_reply(client, id, "This connection already owns another session.");
            return;
        }
    } else {
        if (client->server) {
            struct ipc_client *other;
            wl_list_for_each(other, &client->server->clients, link)
                if (other != client && other->session && !strcmp(other->session, token)) {
                    if (has_id)
                        ipc_error_reply(client, id,
                            "That session is already bound to another connection.");
                    return;
                }
        }
        client->session = strdup(token);
        if (!client->session) {
            if (has_id) ipc_error_reply(client, id, "Cannot allocate the agent session.");
            return;
        }
    }
    if (has_id) {
        const char *keys[2] = { "session", "owner" };
        lisp_value values[2] = { lisp_cstring(token), lisp_cstring(token) };
        ipc_reply(client, id, json_build_object(2, keys, values));
    }
}

static void ipc_dispatch(struct ipc_server *server, struct ipc_client *client,
        const char *text, size_t length) {
    lisp_value request;
    char error[512];
    if (json_parse(text, length, true, &request, error, sizeof(error))) {
        char message[600];
        snprintf(message, sizeof(message), "ignoring an invalid request line (%s)", error);
        ipc_log(message);
        return;
    }
    if (!json_objectp(request)) {
        ipc_log("ignoring a request that is not an object");
        return;
    }
    lisp_value id = lisp_nil();
    bool has_id = json_has(request, "id", &id);
    lisp_value method_value = lisp_nil();
    bool has_method = json_has(request, "method", &method_value);
    size_t method_length = 0;
    const char *method = has_method ? lisp_get_string(method_value, &method_length) : NULL;
    if (!method || !method_length ||
            (has_id && (!lisp_intp(id) || lisp_get_double(id) < 0))) {
        ipc_log("ignoring a request with an invalid method or ID");
        return;
    }
    if (server->read_only && !ipc_session_method(method, method_length)) {
        ipc_log("refusing a privileged method on the session socket");
        if (has_id) ipc_error_reply(client, id, "The session socket is read-only.");
        return;
    }
    lisp_value params = json_get(request, "params");
    if (method_length == 13 && !memcmp(method, "agent_session", 13)) {
        ipc_agent_session(client, has_id, id, params);
        return;
    }
    bool screencast = method_length == 17 && !memcmp(method, "screencast_select", 17);
    if (screencast && !has_id) return;
    uint64_t request_id = has_id ? lisp_get_uint(id) : 0;
    if (screencast) {
        server->screencast_active = true;
        server->screencast_early_token = 0;
        free(server->screencast_early_reply);
        server->screencast_early_reply = NULL;
    }
    lisp_value arguments[2] = { lisp_string(method, method_length), params };
    lisp_value result = lisp_nil();
    lisp_set_limits(5000000, 1000000000ULL);
    char failure[4 * IPC_ERROR_CHARACTERS + 1];
    bool previous_read_only = ipc_request_read_only;
    const char *previous_session = ipc_request_session;
    bool subscribing = method_length == 9 && !memcmp(method, "subscribe", 9);
    bool previous_subscribed = client->subscribed;
    char **previous_events = client->events;
    size_t previous_event_count = client->event_count;
    if (subscribing) {
        client->subscribed = true;
        client->events = NULL;
        client->event_count = 0;
        ipc_set_subscription_events(client, params);
    }
    ipc_request_read_only = server->read_only;
    ipc_request_session = client->session;
    policy_hook_begin(true);
    int failed = policy_call(POLICY_HOOK_JSON, 2, arguments, &result, failure, sizeof(failure));
    policy_hook_end_keep();
    ipc_request_read_only = previous_read_only;
    ipc_request_session = previous_session;
    if (failed) {
        if (subscribing) {
            for (size_t i = 0; i < client->event_count; i++) free(client->events[i]);
            free(client->events);
            client->events = previous_events;
            client->event_count = previous_event_count;
            client->subscribed = previous_subscribed;
        }
        if (screencast) {
            server->screencast_active = false;
            free(server->screencast_early_reply);
            server->screencast_early_reply = NULL;
            server->screencast_early_token = 0;
        }
        size_t characters = 0, end = 0;
        for (; failure[end]; end++) {
            if (((unsigned char)failure[end] & 0xc0) != 0x80 &&
                    characters++ == IPC_ERROR_CHARACTERS) break;
        }
        failure[end] = '\0';
        if (subscribing) ipc_sync_input_stream();
        if (has_id) ipc_error_reply(client, id, failure);
        return;
    }
    if (screencast) {
        server->screencast_active = false;
        char *early = server->screencast_early_reply;
        uint64_t early_token = server->screencast_early_token;
        server->screencast_early_reply = NULL;
        server->screencast_early_token = 0;
        lisp_value action = lisp_nil();
        lisp_value token_value = lisp_nil();
        size_t action_length = 0;
        const char *action_name = json_objectp(result) && json_has(result, "action", &action) ?
            lisp_get_string(action, &action_length) : NULL;
        if (action_name && action_length == 7 && !memcmp(action_name, "pending", 7) &&
                json_has(result, "token", &token_value) && lisp_intp(token_value) &&
                lisp_get_double(token_value) > 0) {
            uint64_t token = lisp_get_uint(token_value);
            if (early && early_token == token) {
                char header[48];
                int n = snprintf(header, sizeof(header), "{\"id\":%llu,\"result\":",
                    (unsigned long long)request_id);
                if (n > 0 && (size_t)n < sizeof(header) &&
                        ipc_queue(client, header, (size_t)n) &&
                        ipc_queue(client, early, strlen(early)))
                    ipc_queue(client, "}\n", 2);
                free(early);
                return;
            }
            free(early);
            struct ipc_screencast *pending = calloc(1, sizeof(*pending));
            if (!pending) {
                ipc_error_reply(client, id, "Cannot retain the pending screencast request.");
                return;
            }
            pending->client = client;
            pending->token = token;
            pending->id = request_id;
            wl_list_insert(&server->screencasts, &pending->link);
            return;
        }
        free(early);
    }
    if (subscribing) {
        ipc_apply_subscription(client, result);
        for (size_t i = 0; i < previous_event_count; i++) free(previous_events[i]);
        free(previous_events);
        ipc_sync_input_stream();
    }
    if (has_id) ipc_reply(client, id, result);
}

static bool ipc_next_line(struct ipc_client *client, const char **text, size_t *length,
        bool *oversized) {
    *oversized = false;
    if (!client->in) return false;
    size_t start = client->in_start;
    size_t scan = client->in_scan > start ? client->in_scan : start;
    char *newline = memchr(client->in + scan, '\n', client->in_length - scan);
    if (!newline) {
        client->in_scan = client->in_length;
        if (client->in_length - start > IPC_FRAME_LIMIT) *oversized = true;
        return false;
    }
    size_t end = (size_t)(newline - client->in);
    if (end - start > IPC_FRAME_LIMIT) {
        *oversized = true;
        return false;
    }
    *text = client->in + start;
    *length = end - start;
    client->in_start = end + 1;
    client->in_scan = client->in_start;
    return true;
}

static bool ipc_append(struct ipc_client *client, const char *data, size_t length) {
    if (client->in_start) {
        memmove(client->in, client->in + client->in_start, client->in_length - client->in_start);
        client->in_length -= client->in_start;
        client->in_scan = client->in_scan > client->in_start ? client->in_scan - client->in_start : 0;
        client->in_start = 0;
    }
    if (client->in_length + length > client->in_capacity) {
        size_t capacity = client->in_capacity ? client->in_capacity : 4096;
        while (capacity < client->in_length + length) capacity *= 2;
        char *buffer = realloc(client->in, capacity);
        if (!buffer) return false;
        client->in = buffer;
        client->in_capacity = capacity;
    }
    memcpy(client->in + client->in_length, data, length);
    client->in_length += length;
    return true;
}

static void ipc_read_client(struct ipc_server *server, struct ipc_client *client,
        uint64_t deadline) {
    size_t read_bytes = 0;
    int requests = 0;
    char buffer[4096];
    while (!client->dead && requests < IPC_REQUEST_QUOTA && loop_now_ms() < deadline) {
        const char *text = NULL;
        size_t length = 0;
        bool oversized = false;
        if (ipc_next_line(client, &text, &length, &oversized)) {
            requests++;
            if (!ipc_blank(text, length))
                ipc_dispatch(server, client, text, length);
            continue;
        }
        if (oversized) {
            ipc_log("dropping a client whose request exceeds 1 MiB");
            ipc_kill(client);
            return;
        }
        if (client->read_eof || read_bytes >= IPC_IO_QUOTA) return;
        size_t wanted = IPC_IO_QUOTA - read_bytes;
        if (wanted > sizeof(buffer)) wanted = sizeof(buffer);
        ssize_t count = read(client->fd, buffer, wanted);
        if (count < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            ipc_kill(client);
            return;
        }
        if (!count) {
            client->read_eof = true;
            ipc_release_session(client);
            return;
        }
        read_bytes += (size_t)count;
        if (!ipc_append(client, buffer, (size_t)count)) {
            ipc_kill(client);
            return;
        }
    }
}

static bool ipc_client_has_screencast(const struct ipc_client *client) {
    if (!client->server) return false;
    struct ipc_screencast *pending;
    wl_list_for_each(pending, &client->server->screencasts, link)
        if (pending->client == client) return true;
    return false;
}

static bool ipc_drained(struct ipc_client *client) {
    if (!client->read_eof) return false;
    if (!client->hangup && ipc_client_has_screencast(client)) return false;
    if (client->out_offset < client->out_length) return false;
    if (!client->in) return true;
    return !memchr(client->in + client->in_start, '\n', client->in_length - client->in_start);
}

static int ipc_accept(int listener) {
    int fd = accept4(listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) return -1;
    struct ucred peer;
    socklen_t length = sizeof(peer);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &length) < 0 ||
            peer.uid != getuid()) {
        close(fd);
        errno = EACCES;
        return -1;
    }
    return fd;
}

void ipc_serve(struct ipc_server *server) {
    if (!server) return;
    uint64_t deadline = loop_now_ms() + IPC_SERVE_MS;
    if (server->readable) {
        server->readable = false;
        for (int i = 0; i < IPC_ACCEPT_QUOTA; i++) {
            int fd = ipc_accept(server->fd);
            if (fd < 0) {
                if (errno == EACCES) continue;
                break;
            }
            if (wl_list_length(&server->clients) >= IPC_CLIENT_LIMIT) {
                close(fd);
                continue;
            }
            struct ipc_client *client = calloc(1, sizeof(*client));
            if (!client) {
                close(fd);
                continue;
            }
            client->server = server;
            client->fd = fd;
            client->core_watch = core_watch_fd(fd);
            wl_list_init(&client->link);
            wl_list_insert(&server->clients, &client->link);
            client->watch = loop_watch_fd(NULL, fd,
                WL_EVENT_READABLE, ipc_ready, client);
            if (!client->watch) {
                ipc_reap(client);
                continue;
            }
            client->readable = true;
        }
    }
    struct ipc_client *client, *next;
    wl_list_for_each_safe(client, next, &server->clients, link) {
        if (client->dead) {
            ipc_reap(client);
            continue;
        }
        if (client->read_eof || client->hangup) ipc_release_session(client);
        size_t written = ipc_flush(client, IPC_IO_QUOTA);
        ipc_read_client(server, client, deadline);
        if (!client->dead) ipc_flush(client, IPC_IO_QUOTA - written);
        if (!client->dead && ipc_drained(client)) ipc_kill(client);
        if (client->dead) ipc_reap(client);
        if (loop_now_ms() >= deadline) break;
    }
}

static struct ipc_server *ipc_server_create(int fd, bool read_only) {
    struct ipc_server *result = calloc(1, sizeof(*result));
    if (!result) return NULL;
    wl_list_init(&result->clients);
    wl_list_init(&result->screencasts);
    result->fd = fd;
    result->read_only = read_only;
    int flags = fcntl(fd, F_GETFL);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    result->watch = loop_watch_fd(NULL, fd, WL_EVENT_READABLE, ipc_server_ready, result);
    if (!result->watch) {
        close(fd);
        free(result);
        return NULL;
    }
    if (!ipc_read_only_defined) {
        lisp_define_primitive("%ipc-read-only-p", prim_ipc_read_only, 0, 0);
        ipc_read_only_defined = true;
    }
    if (!ipc_session_defined) {
        lisp_define_primitive("%ipc-session", prim_ipc_session, 0, 0);
        ipc_session_defined = true;
    }
    wl_list_insert(&ipc_servers, &result->link);
    return result;
}

struct ipc_server *ipc_adopt(int fd) {
    return ipc_server_create(fd, false);
}

void ipc_stop(struct ipc_server *server) {
    if (!server) return;
    struct ipc_client *client, *next;
    wl_list_for_each_safe(client, next, &server->clients, link)
        ipc_reap(client);
    if (server->watch) loop_remove(server->watch);
    if (server->fd >= 0) close(server->fd);
    free(server->screencast_early_reply);
    server->screencast_early_reply = NULL;
    wl_list_remove(&server->link);
    free(server);
}

bool ipc_pending(struct ipc_server *server) {
    if (!server) return false;
    struct ipc_client *client;
    wl_list_for_each(client, &server->clients, link) {
        if (!client->dead && client->out_offset < client->out_length) return true;
    }
    return false;
}

void ipc_drain(struct ipc_server *server, uint64_t budget_ms) {
    if (!server) return;
    uint64_t deadline = loop_now_ms() + budget_ms;
    while (ipc_pending(server) && loop_now_ms() < deadline) {
        struct ipc_client *client, *next;
        wl_list_for_each_safe(client, next, &server->clients, link) {
            if (client->dead) {
                ipc_reap(client);
                continue;
            }
            ipc_flush(client, IPC_IO_QUOTA);
            if (!client->dead && ipc_drained(client)) ipc_kill(client);
            if (client->dead) ipc_reap(client);
        }
        if (!ipc_pending(server)) break;
        struct timespec pause = { .tv_sec = 0, .tv_nsec = 1000000 };
        nanosleep(&pause, NULL);
    }
}

bool ipc_subscribed(void) {
    struct ipc_server *server;
    wl_list_for_each(server, &ipc_servers, link) {
        struct ipc_client *client;
        wl_list_for_each(client, &server->clients, link)
            if (!client->dead && client->subscribed) return true;
    }
    return false;
}

void ipc_screencast_answer(uint64_t token, lisp_value result) {
    struct ipc_server *server;
    wl_list_for_each(server, &ipc_servers, link) {
        struct ipc_screencast *pending, *next;
        wl_list_for_each_safe(pending, next, &server->screencasts, link) {
            if (pending->token != token) continue;
            struct ipc_client *client = pending->client;
            uint64_t id = pending->id;
            wl_list_remove(&pending->link);
            free(pending);
            if (!client->dead) {
                ipc_reply(client, lisp_uint(id), result);
                ipc_flush(client, IPC_IO_QUOTA);
            }
            return;
        }
        if (!server->screencast_active) continue;
        char error[256];
        char *text = json_write(result, false, error, sizeof(error));
        if (!text) {
            ipc_log("cannot serialize a screencast reply");
            return;
        }
        free(server->screencast_early_reply);
        server->screencast_early_token = token;
        server->screencast_early_reply = text;
        return;
    }
}

void ipc_broadcast(const char *name, lisp_value payload) {
    const char *keys[2] = { "event", "payload" };
    lisp_value values[2] = { lisp_cstring(name), payload };
    lisp_value event = json_build_object(2, keys, values);
    char error[256];
    char *text = json_write(event, false, error, sizeof(error));
    if (!text) {
        ipc_log("cannot serialize a broadcast");
        return;
    }
    size_t length = strlen(text);
    bool input = ipc_input_event(name);
    struct ipc_server *server;
    wl_list_for_each(server, &ipc_servers, link) {
        if (server->read_only && input) continue;
        struct ipc_client *client, *next;
        wl_list_for_each_safe(client, next, &server->clients, link) {
            if (client->dead || !client->subscribed) continue;
            if (client->event_count) {
                bool wanted = false;
                for (size_t i = 0; i < client->event_count; i++)
                    if (!strcmp(client->events[i], name)) wanted = true;
                if (!wanted) continue;
            }
            if (!ipc_queue(client, text, length) || !ipc_queue(client, "\n", 1)) continue;
            ipc_flush(client, IPC_IO_QUOTA);
        }
    }
    free(text);
}

struct reader {
    int fd;
    char *data;
    size_t start, length, capacity;
};

static int reader_line(struct reader *reader, char **line, size_t *length, char *error,
        size_t error_size) {
    for (;;) {
        char *newline = NULL;
        if (reader->length > reader->start)
            newline = memchr(reader->data + reader->start, '\n', reader->length - reader->start);
        if (newline) {
            size_t size = (size_t)(newline - (reader->data + reader->start));
            char *copy = malloc(size + 1);
            if (!copy) {
                snprintf(error, error_size, "Cannot allocate the IPC line.");
                return -1;
            }
            memcpy(copy, reader->data + reader->start, size);
            copy[size] = '\0';
            reader->start += size + 1;
            *line = copy;
            *length = size;
            return 1;
        }
        if (reader->length - reader->start > IPC_FRAME_LIMIT) {
            snprintf(error, error_size, "IPC response exceeds 1 MiB.");
            return -1;
        }
        if (reader->length + 4096 > reader->capacity) {
            if (reader->start) {
                memmove(reader->data, reader->data + reader->start, reader->length - reader->start);
                reader->length -= reader->start;
                reader->start = 0;
            }
            if (reader->length + 4096 > reader->capacity) {
                size_t capacity = reader->capacity ? reader->capacity * 2 : 8192;
                while (capacity < reader->length + 4096) capacity *= 2;
                char *data = realloc(reader->data, capacity);
                if (!data) {
                    snprintf(error, error_size, "Cannot allocate the IPC line.");
                    return -1;
                }
                reader->data = data;
                reader->capacity = capacity;
            }
        }
        ssize_t count = read(reader->fd, reader->data + reader->length, 4096);
        if (count < 0) {
            if (errno == EINTR) continue;
            snprintf(error, error_size, "IPC server closed the connection.");
            return -1;
        }
        if (!count) {
            snprintf(error, error_size, "IPC server closed the connection.");
            return -1;
        }
        reader->length += (size_t)count;
    }
}

static int write_all(int fd, const char *data, size_t length) {
    size_t offset = 0;
    while (offset < length) {
        ssize_t count = write(fd, data + offset, length - offset);
        if (count < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (!count) return -1;
        offset += (size_t)count;
    }
    return 0;
}

static int ipc_client_run(const char *path, const char *method, lisp_value params,
        lisp_value *result_out, char *error, size_t error_size) {
    if (error && error_size) error[0] = '\0';
    const char *keys[3] = { "id", "method", "params" };
    lisp_value values[3] = { lisp_int(1), lisp_cstring(method), params };
    lisp_value request = json_build_object(lisp_nilp(params) ? 2 : 3, keys, values);
    char write_error[256];
    char *text = json_write(request, false, write_error, sizeof(write_error));
    if (!text) {
        snprintf(error, error_size, "%s", write_error);
        return 1;
    }
    size_t length = strlen(text);
    if (length > (size_t)IPC_FRAME_LIMIT + 1) {
        free(text);
        snprintf(error, error_size, "IPC request exceeds 1 MiB.");
        return 1;
    }
    int fd = desktop_connect_unix(path, 5);
    if (fd < 0) {
        snprintf(error, error_size, "Cannot connect to %s: %s.", path, strerror(errno));
        free(text);
        return 1;
    }
    if (write_all(fd, text, length) || write_all(fd, "\n", 1)) {
        snprintf(error, error_size, "Cannot send the IPC request.");
        free(text);
        close(fd);
        return 1;
    }
    free(text);
    struct reader reader = { .fd = fd };
    int status = 0;
    bool subscribed = !strcmp(method, "subscribe");
    for (;;) {
        char *line = NULL;
        size_t line_length = 0;
        int ready = reader_line(&reader, &line, &line_length, error, error_size);
        if (ready < 0) {
            status = 1;
            break;
        }
        if (ipc_blank(line, line_length)) {
            free(line);
            continue;
        }
        lisp_value frame;
        char parse_error[512];
        if (json_parse(line, line_length, false, &frame, parse_error, sizeof(parse_error))) {
            free(line);
            snprintf(error, error_size, "Invalid IPC response frame: %s", parse_error);
            status = 1;
            break;
        }
        free(line);
        if (!json_objectp(frame)) {
            snprintf(error, error_size, "Invalid IPC response frame.");
            status = 1;
            break;
        }
        lisp_value id = lisp_nil();
        bool has_id = json_has(frame, "id", &id) && lisp_intp(id) && lisp_get_int(id) == 1;
        lisp_value failure = lisp_nil();
        bool has_failure = json_has(frame, "error", &failure);
        lisp_value result = lisp_nil();
        bool has_result = json_has(frame, "result", &result);
        lisp_value event = lisp_nil();
        bool has_event = json_has(frame, "event", &event) && lisp_stringp(event);
        if (has_id && has_failure && lisp_stringp(failure)) {
            status = 1;
            if (result_out) {
                size_t failure_length = 0;
                const char *failure_text = lisp_get_string(failure, &failure_length);
                snprintf(error, error_size, "%.*s", (int)failure_length,
                    failure_text ? failure_text : "request failed");
                break;
            }
            const char *keys2[1] = { "error" };
            lisp_value values2[1] = { failure };
            char *printed = json_write(json_build_object(1, keys2, values2), false,
                parse_error, sizeof(parse_error));
            if (!printed) {
                snprintf(error, error_size, "%s", parse_error);
                break;
            }
            printf("%s\n", printed);
            fflush(stdout);
            free(printed);
            break;
        }
        if (has_id && has_result) {
            if (result_out) *result_out = result;
            else {
                char *printed = json_write(result, true, parse_error, sizeof(parse_error));
                if (!printed) {
                    snprintf(error, error_size, "%s", parse_error);
                    status = 1;
                    break;
                }
                printf("%s\n", printed);
                fflush(stdout);
                free(printed);
            }
            if (!subscribed || result_out) break;
            continue;
        }
        if (has_event) {
            const char *keys2[2] = { "event", "payload" };
            lisp_value values2[2] = { event, json_get(frame, "payload") };
            char *printed = json_write(json_build_object(2, keys2, values2), false,
                parse_error, sizeof(parse_error));
            if (!printed) {
                snprintf(error, error_size, "%s", parse_error);
                status = 1;
                break;
            }
            printf("%s\n", printed);
            fflush(stdout);
            free(printed);
            continue;
        }
        snprintf(error, error_size, "Invalid IPC response frame.");
        status = 1;
        break;
    }
    close(fd);
    free(reader.data);
    return status;
}

int ipc_client(const char *path, const char *method, lisp_value params, char *error,
        size_t error_size) {
    return ipc_client_run(path, method, params, NULL, error, error_size);
}

int ipc_client_result(const char *path, const char *method, lisp_value params,
        lisp_value *result, char *error, size_t error_size) {
    return ipc_client_run(path, method, params, result, error, error_size);
}
