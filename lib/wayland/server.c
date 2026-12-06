#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include "wayland.h"
#include "wayland-server-protocol.h"
#include "server.h"
#include "wire.h"

#define SERVER_ID_START 0xff000000u
#define MAX_OBJECTS 65536u
#define CLIENT_MAX_MESSAGES_PER_TICK 256u
#define CLIENT_MAX_FDS_PER_TICK 32u
#define MAX_FREE_RESOURCES 256u

struct wl_resource {
    struct wl_client *client;
    const struct wl_interface *interface;
    const void *implementation;
    uint32_t id;
    int version;
    void *data;
    wl_resource_destroy_func_t destroy;
    struct wl_list link, destroy_listeners;
};

struct wl_client {
    struct wl_display *display;
    struct wl_event_source *source, *resume;
    struct wl_resource *display_resource;
    struct wl_resource **objects, **server_objects;
    uint32_t object_count, object_cap, server_count, server_cap;
    uint32_t *server_free, server_free_count, server_free_cap;
    pid_t pid; uid_t uid; gid_t gid;
    bool error;
    struct wl_list link, destroy_listeners;
    struct wire wire;
};

struct wl_global {
    struct wl_display *display;
    const struct wl_interface *interface;
    uint32_t name;
    int version;
    void *data;
    wl_global_bind_func_t bind;
    struct wl_list link;
};

struct server_socket {
    int fd, lock_fd;
    struct wl_event_source *source;
    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    char lock_path[sizeof(((struct sockaddr_un *)0)->sun_path) + 5];
    struct wl_list link;
};

struct wl_display {
    struct wl_event_loop *loop;
    struct wl_event_source *terminate_source;
    int terminate_fd;
    uint32_t serial, next_global_name, free_resource_count;
    struct wl_list globals, sockets, clients, registries, destroy_listeners, free_resources;
    wl_display_global_filter_func_t global_filter;
    void *global_filter_data;
    struct wl_array shm_formats;
};

static wl_log_func_t log_handler;
static bool debug_server;
#define LOG(...) wire_vlog(log_handler, __VA_ARGS__)

void wl_log_set_handler_server(wl_log_func_t h) { log_handler = h; }

static void final_emit(struct wl_list *listeners, void *data) {
    while (!wl_list_empty(listeners)) {
        struct wl_list *pos = listeners->next;
        struct wl_listener *l = wl_container_of(pos, l, link);
        wl_list_remove(pos); wl_list_init(pos); l->notify(l, data);
    }
}
static void noop(struct wl_listener *l, void *data) { (void)l; (void)data; }

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdangling-pointer"
void wl_signal_emit_mutable(struct wl_signal *signal, void *data) {
    struct wl_listener cursor = { .notify = noop }, end = { .notify = noop };
    wl_list_insert(&signal->listener_list, &cursor.link);
    wl_list_insert(signal->listener_list.prev, &end.link);
    while (cursor.link.next != &end.link) {
        struct wl_list *pos = cursor.link.next;
        struct wl_listener *l = wl_container_of(pos, l, link);
        wl_list_remove(&cursor.link); wl_list_insert(pos, &cursor.link);
        l->notify(l, data);
    }
    wl_list_remove(&cursor.link); wl_list_remove(&end.link);
}
#pragma GCC diagnostic pop

static inline struct wl_resource *lookup(struct wl_client *c, uint32_t id) {
    if (id < SERVER_ID_START) return id < c->object_count ? c->objects[id] : NULL;
    return (id -= SERVER_ID_START) < c->server_count ? c->server_objects[id] : NULL;
}
static int reserve_client_id(struct wl_client *c, uint32_t id) {
    if (id >= SERVER_ID_START || id >= MAX_OBJECTS || id > c->object_count) { errno = EINVAL; return -1; }
    if (id < c->object_count) { if (c->objects[id]) { errno = EINVAL; return -1; } return 0; }
    if (!wire_grow((void **)&c->objects, &c->object_cap, id + 1, sizeof(*c->objects))) return -1;
    c->objects[c->object_count++] = NULL;
    return 0;
}
static uint32_t take_server_id(struct wl_client *c) {
    if (c->server_free_count) return c->server_free[--c->server_free_count];
    if (c->server_count >= MAX_OBJECTS) { errno = ENOSPC; return 0; }
    if (!wire_grow((void **)&c->server_objects, &c->server_cap, c->server_count + 1, sizeof(*c->server_objects))) return 0;
    c->server_objects[c->server_count] = NULL;
    return SERVER_ID_START + c->server_count++;
}
static const char *object_name(void *ctx, uint32_t id, char *buf, size_t size) {
    if (!id) return "nil";
    struct wl_resource *r = lookup(ctx, id);
    snprintf(buf, size, "%s#%u", r ? r->interface->name : "[unknown]", id);
    return buf;
}
void wl_resource_post_event(struct wl_resource *resource, uint32_t opcode, ...) {
    struct wl_client *client = resource->client;
    if (client->error) return;
    const struct wl_message *message = &resource->interface->events[opcode];
    struct wire_sig sig;
    if (wire_parse_sig(message->signature, &sig) < 0) { client->error = true; return; }
    union wl_argument args[WIRE_MAX_ARGS];
    va_list ap; va_start(ap, opcode); wire_args_from_va(&sig, args, ap); va_end(ap);
    for (int i = 0; i < sig.count; i++) {
        char t = sig.type[i];
        if (t == 'o' || t == 'n') {
            struct wl_resource *r = (struct wl_resource *)args[i].o;
            if (r && r->client != client) {
                LOG("compositor bug: The compositor tried to use an object from one client in a '%s.%s' for a different client.\n",
                    resource->interface->name, message->name);
                client->error = true; return;
            }
            if (!r && (t == 'n' || !sig.nullable[i])) {
                LOG("error marshalling arguments for %s (signature %s): null value passed for arg %i\n",
                    message->name, message->signature, i);
                client->error = true; return;
            }
            args[i].u = r ? r->id : 0;
        } else if (t == 's' && !args[i].s && !sig.nullable[i]) {
            LOG("error marshalling arguments for %s (signature %s): null value passed for arg %i\n",
                message->name, message->signature, i);
            client->error = true; return;
        }
    }
    if (debug_server) wire_log(true, true, resource->interface, resource->id, message, &sig, args, object_name, client);
    if (wire_send(&client->wire, resource->id, opcode, &sig, args) < 0) client->error = true;
}
static void post_error_vargs(struct wl_resource *r, uint32_t code, const char *msg, va_list ap) {
    struct wl_client *c = r->client;
    char buf[128]; vsnprintf(buf, sizeof(buf), msg, ap);
    if (c->error || !c->display_resource) return;
    wl_resource_post_event(c->display_resource, WL_DISPLAY_ERROR, r, code, buf);
    c->error = true;
}
void wl_resource_post_error(struct wl_resource *r, uint32_t code, const char *msg, ...) {
    va_list ap; va_start(ap, msg); post_error_vargs(r, code, msg, ap); va_end(ap);
}
void wl_client_post_implementation_error(struct wl_client *c, const char *msg, ...) {
    va_list ap; va_start(ap, msg); post_error_vargs(c->display_resource, WL_DISPLAY_ERROR_IMPLEMENTATION, msg, ap); va_end(ap);
}
void wl_client_post_no_memory(struct wl_client *c) {
    wl_resource_post_error(c->display_resource, WL_DISPLAY_ERROR_NO_MEMORY, "no memory");
}
void wl_resource_post_no_memory(struct wl_resource *r) { wl_client_post_no_memory(r->client); }

struct wl_resource *wl_resource_create(struct wl_client *c, const struct wl_interface *iface,
        int version, uint32_t id) {
    struct wl_display *d = c->display;
    struct wl_resource *r;
    if (d->free_resource_count) {
        r = wl_container_of(d->free_resources.next, r, link);
        wl_list_remove(&r->link); d->free_resource_count--;
        memset(r, 0, sizeof(*r));
    } else if (!(r = calloc(1, sizeof(*r)))) return NULL;
    if (!id && !(id = take_server_id(c))) { free(r); return NULL; }
    *r = (struct wl_resource){ .id = id, .interface = iface, .client = c, .version = version };
    wl_list_init(&r->link); wl_list_init(&r->destroy_listeners);
    if (id < SERVER_ID_START) {
        if (id > c->object_count || (id < c->object_count && c->objects[id])) {
            wl_resource_post_error(c->display_resource, WL_DISPLAY_ERROR_INVALID_OBJECT, "invalid new id %d", id);
            free(r); return NULL;
        }
        if (id == c->object_count && reserve_client_id(c, id) < 0) { free(r); return NULL; }
        c->objects[id] = r;
    } else {
        c->server_objects[id - SERVER_ID_START] = r;
    }
    return r;
}
void wl_resource_destroy(struct wl_resource *r) {
    struct wl_client *c = r->client;
    struct wl_display *d = c->display;
    uint32_t id = r->id;
    final_emit(&r->destroy_listeners, r);
    if (r->destroy) r->destroy(r);
    if (id < SERVER_ID_START) {
        if (c->display_resource) wl_resource_post_event(c->display_resource, WL_DISPLAY_DELETE_ID, id);
        c->objects[id] = NULL;
    } else {
        c->server_objects[id - SERVER_ID_START] = NULL;
        if (wire_grow((void **)&c->server_free, &c->server_free_cap, c->server_free_count + 1, sizeof(*c->server_free)))
            c->server_free[c->server_free_count++] = id;
    }
    if (d->free_resource_count < MAX_FREE_RESOURCES) { wl_list_insert(&d->free_resources, &r->link); d->free_resource_count++; }
    else free(r);
}
void wl_resource_set_implementation(struct wl_resource *r, const void *impl, void *data, wl_resource_destroy_func_t d) {
    r->implementation = impl; r->data = data; r->destroy = d;
}
uint32_t wl_resource_get_id(struct wl_resource *r) { return r->id; }
struct wl_list *wl_resource_get_link(struct wl_resource *r) { return &r->link; }
struct wl_resource *wl_resource_from_link(struct wl_list *l) { return wl_container_of(l, (struct wl_resource *)NULL, link); }
struct wl_client *wl_resource_get_client(struct wl_resource *r) { return r->client; }
void wl_resource_set_user_data(struct wl_resource *r, void *data) { r->data = data; }
void *wl_resource_get_user_data(struct wl_resource *r) { return r->data; }
int wl_resource_get_version(struct wl_resource *r) { return r->version; }
static inline bool iface_eq(const struct wl_interface *a, const struct wl_interface *b) {
    return a == b || !strcmp(a->name, b->name);
}
int wl_resource_instance_of(struct wl_resource *r, const struct wl_interface *iface, const void *impl) {
    return iface_eq(r->interface, iface) && r->implementation == impl;
}
void wl_resource_add_destroy_listener(struct wl_resource *r, struct wl_listener *l) {
    wl_list_insert(r->destroy_listeners.prev, &l->link);
}
struct wl_listener *wl_resource_get_destroy_listener(struct wl_resource *r, wl_notify_func_t notify) {
    struct wl_listener *l;
    wl_list_for_each(l, &r->destroy_listeners, link) if (l->notify == notify) return l;
    return NULL;
}
static void destroy_client_with_error(struct wl_client *c, const char *reason) {
    LOG("%s (pid %u)\n", reason, (unsigned)c->pid);
    wl_client_destroy(c);
}
static void client_resume(void *data);

static void client_dispatch(struct wl_client *c) {
    struct wire *wire = &c->wire;
    uint32_t message[WL_MAX_MESSAGE_SIZE / 4], processed = 0, fds_taken = 0, len = wire_pending(wire);
    while (len >= 8) {
        if (processed >= CLIENT_MAX_MESSAGES_PER_TICK || fds_taken >= CLIENT_MAX_FDS_PER_TICK) {
            if (!c->resume) c->resume = wl_event_loop_add_idle(c->display->loop, client_resume, c);
            break;
        }
        const uint32_t *p = wire_peek(wire);
        uint32_t header[2]; memcpy(header, p, sizeof(header));
        uint32_t id = header[0], opcode = header[1] & 0xffff, size = header[1] >> 16;
        if (size < 8 || (size & 3) || size > WL_MAX_MESSAGE_SIZE) {
            wl_resource_post_error(c->display_resource, WL_DISPLAY_ERROR_INVALID_METHOD, "invalid message length %u", size);
            break;
        }
        if (len < size) break;
        struct wl_resource *r = lookup(c, id);
        if (!r) { wl_resource_post_error(c->display_resource, WL_DISPLAY_ERROR_INVALID_OBJECT, "invalid object %u", id); break; }
        if (opcode >= (uint32_t)r->interface->method_count) {
            wl_resource_post_error(c->display_resource, WL_DISPLAY_ERROR_INVALID_METHOD,
                "invalid method %d, object %s#%u", (int)opcode, r->interface->name, id);
            break;
        }
        const struct wl_message *m = &r->interface->methods[opcode];
        struct wire_sig sig;
        if (wire_parse_sig(m->signature, &sig) < 0) {
            wl_resource_post_error(c->display_resource, WL_DISPLAY_ERROR_INVALID_METHOD,
                "invalid arguments for %s#%u.%s", r->interface->name, id, m->name);
            break;
        }
        if (r->version > 0 && r->version < sig.since) {
            wl_resource_post_error(c->display_resource, WL_DISPLAY_ERROR_INVALID_METHOD,
                "invalid version for %s#%u.%s (%d, need at least %d)", r->interface->name, id, m->name, r->version, sig.since);
            break;
        }
        union wl_argument args[WIRE_MAX_ARGS];
        struct wl_array arrays[WIRE_MAX_ARGS];
        uint32_t fds_before = wire->fds_in_count;
        memcpy(message, p, size);
        int count = wire_decode(wire, message, size, &sig, args, arrays);
        if (wire->fds_in_count < fds_before) fds_taken += fds_before - wire->fds_in_count;
        wire_consume(wire, size);
        bool valid = count >= 0;
        for (int i = 0; i < count && valid; i++) {
            if (sig.type[i] == 'n') {
                if (reserve_client_id(c, args[i].u) < 0) {
                    if (errno == EINVAL) LOG("not a valid new object id (%u), message %s(%s)\n", args[i].u, m->name, m->signature);
                    valid = false;
                }
            } else if (sig.type[i] == 'o') {
                uint32_t obj = args[i].u;
                struct wl_resource *t = obj ? lookup(c, obj) : NULL;
                if (obj && !t) { LOG("unknown object (%u), message %s(%s)\n", obj, m->name, m->signature); valid = false; }
                else if (t && m->types[i] && !iface_eq(t->interface, m->types[i])) {
                    LOG("invalid object (%u), type (%s), message %s(%s)\n", obj, t->interface->name, m->name, m->signature);
                    valid = false;
                }
                args[i].o = (struct wl_object *)t;
            }
        }
        if (!valid) {
            if (count >= 0) wire_close_fds(&sig, args, count);
            wl_resource_post_error(c->display_resource, WL_DISPLAY_ERROR_INVALID_METHOD,
                "invalid arguments for %s#%u.%s", r->interface->name, id, m->name);
            break;
        }
        if (debug_server) {
            union wl_argument shown[WIRE_MAX_ARGS];
            memcpy(shown, args, (size_t)count * sizeof(shown[0]));
            for (int i = 0; i < count; i++)
                if (sig.type[i] == 'o') shown[i].u = args[i].o ? ((struct wl_resource *)args[i].o)->id : 0;
            wire_log(true, false, r->interface, id, m, &sig, shown, object_name, c);
        }
        void (* const *impl)(void) = r->implementation;
        if (!impl || !impl[opcode]) {
            LOG("no implementation for request %s of %s#%u\n", m->name, r->interface->name, id);
            wire_close_fds(&sig, args, count);
            wl_resource_post_error(c->display_resource, WL_DISPLAY_ERROR_INVALID_METHOD,
                "%s#%u.%s is not implemented", r->interface->name, id, m->name);
            break;
        }
        wire_invoke(impl[opcode], c, r, &sig, args);
        processed++;
        if (c->error) break;
        len = wire_pending(wire);
    }
    if (c->error) destroy_client_with_error(c, "error in client communication");
}
static void client_resume(void *data) {
    struct wl_client *c = data;
    c->resume = NULL;
    if (c->error) destroy_client_with_error(c, "error in client communication");
    else client_dispatch(c);
}
static int client_data(int fd, uint32_t mask, void *data) {
    struct wl_client *c = data; (void)fd;
    if (mask & WL_EVENT_HANGUP) { wl_client_destroy(c); return 1; }
    if (mask & WL_EVENT_ERROR) { destroy_client_with_error(c, "socket error"); return 1; }
    if (mask & WL_EVENT_WRITABLE) {
        int len = wire_flush(&c->wire);
        if (len < 0 && errno != EAGAIN) { destroy_client_with_error(c, "failed to flush client connection"); return 1; }
        if (len >= 0) wl_event_source_fd_update(c->source, WL_EVENT_READABLE);
    }
    if (mask & WL_EVENT_READABLE) {
        int len = wire_read(&c->wire);
        if (len == 0 || (len < 0 && errno != EAGAIN)) { destroy_client_with_error(c, "failed to read client connection"); return 1; }
        client_dispatch(c);
    }
    return 1;
}
static void display_sync(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    (void)r;
    struct wl_resource *cb = wl_resource_create(c, &wl_callback_interface, 1, id);
    if (!cb) { wl_client_post_no_memory(c); return; }
    wl_callback_send_done(cb, c->display->serial);
    wl_resource_destroy(cb);
}
static bool global_visible(const struct wl_client *c, const struct wl_global *g) {
    return !c->display->global_filter || c->display->global_filter(c, g, c->display->global_filter_data);
}
static void registry_bind(struct wl_client *c, struct wl_resource *r, uint32_t name,
        const char *iface, uint32_t version, uint32_t id) {
    struct wl_display *d = r->data;
    struct wl_global *g;
    wl_list_for_each(g, &d->globals, link) if (g->name == name) break;
    if (&g->link == &d->globals || !global_visible(c, g))
        wl_resource_post_error(r, WL_DISPLAY_ERROR_INVALID_OBJECT, "global %s (%u) is unavailable", iface, name);
    else if (strcmp(g->interface->name, iface))
        wl_resource_post_error(r, WL_DISPLAY_ERROR_INVALID_OBJECT, "invalid interface for global %u: expected %s, got %s",
            name, g->interface->name, iface);
    else if (!version)
        wl_resource_post_error(r, WL_DISPLAY_ERROR_INVALID_OBJECT, "invalid version for global %s (%u): 0 is not a valid version",
            iface, name);
    else if ((uint32_t)g->version < version)
        wl_resource_post_error(r, WL_DISPLAY_ERROR_INVALID_OBJECT, "invalid version for global %s (%u): expected at most %d, got %d",
            iface, name, g->version, (int)version);
    else g->bind(c, g->data, version, id);
}
static const struct wl_registry_interface registry_implementation = { registry_bind };
static void unlink_registry(struct wl_resource *r) { wl_list_remove(&r->link); }

static void display_get_registry(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct wl_display *d = r->data;
    struct wl_resource *reg = wl_resource_create(c, &wl_registry_interface, 1, id);
    if (!reg) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(reg, &registry_implementation, d, unlink_registry);
    wl_list_insert(&d->registries, &reg->link);
    struct wl_global *g;
    wl_list_for_each(g, &d->globals, link)
        if (global_visible(c, g))
            wl_resource_post_event(reg, WL_REGISTRY_GLOBAL, g->name, g->interface->name, (uint32_t)g->version);
}
static const struct wl_display_interface display_implementation = { display_sync, display_get_registry };
static void display_resource_destroyed(struct wl_resource *r) { r->client->display_resource = NULL; }

struct wl_client *wl_client_create(struct wl_display *d, int fd) {
    struct wl_client *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->display = d; wl_list_init(&c->destroy_listeners);
    struct ucred cred; socklen_t len = sizeof(cred);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) < 0) { free(c); return NULL; }
    c->pid = cred.pid; c->uid = cred.uid; c->gid = cred.gid;
    if (!wire_init(&c->wire, fd) || reserve_client_id(c, 0) < 0 ||
        !(c->display_resource = wl_resource_create(c, &wl_display_interface, 1, 1))) goto fail;
    wl_resource_set_implementation(c->display_resource, &display_implementation, d, display_resource_destroyed);
    if (!(c->source = loop_add_owned_fd(d->loop, fd, WL_EVENT_READABLE, client_data, c))) goto fail;
    wl_list_insert(d->clients.prev, &c->link);
    return c;
fail:
    free(c->display_resource); free(c->wire.out); free(c->objects); free(c);
    return NULL;
}
void wl_client_destroy(struct wl_client *c) {
    if (wl_list_empty(&c->link)) { c->error = true; LOG("wl_client_destroy: encountered re-entrant client destruction.\n"); return; }
    wl_list_remove(&c->link); wl_list_init(&c->link);
    final_emit(&c->destroy_listeners, c);
    wire_flush(&c->wire);
    for (uint32_t i = 0; i < c->object_count; i++) if (c->objects[i]) wl_resource_destroy(c->objects[i]);
    for (uint32_t i = 0; i < c->server_count; i++) if (c->server_objects[i]) wl_resource_destroy(c->server_objects[i]);
    if (c->resume) { wl_event_source_remove(c->resume); c->resume = NULL; }
    wl_event_source_remove(c->source);
    c->wire.fd = -1; wire_release(&c->wire);
    free(c->objects); free(c->server_objects); free(c->server_free); free(c);
}
void wl_client_get_credentials(const struct wl_client *c, pid_t *pid, uid_t *uid, gid_t *gid) {
    if (pid) *pid = c->pid;
    if (uid) *uid = c->uid;
    if (gid) *gid = c->gid;
}
void wl_client_add_destroy_listener(struct wl_client *c, struct wl_listener *l) {
    wl_list_insert(c->destroy_listeners.prev, &l->link);
}
struct wl_display *wl_client_get_display(const struct wl_client *c) { return c->display; }

static int terminate_ready(int fd, uint32_t mask, void *data) {
    uint64_t v; (void)mask; (void)data;
    if (read(fd, &v, sizeof(v)) < 0) {}
    return 0;
}
struct wl_display *wl_display_create(void) {
    const char *dbg = getenv("WAYLAND_DEBUG");
    if (dbg && (wire_env_token(dbg, "server") || wire_env_token(dbg, "1"))) debug_server = true;
    struct wl_display *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    if (!(d->loop = wl_event_loop_create())) { free(d); return NULL; }
    d->terminate_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (d->terminate_fd < 0 || !(d->terminate_source = loop_add_owned_fd(d->loop, d->terminate_fd,
            WL_EVENT_READABLE, terminate_ready, NULL))) {
        if (d->terminate_fd >= 0) close(d->terminate_fd);
        wl_event_loop_destroy(d->loop); free(d); return NULL;
    }
    wl_list_init(&d->globals); wl_list_init(&d->sockets); wl_list_init(&d->clients);
    wl_list_init(&d->registries); wl_list_init(&d->destroy_listeners); wl_list_init(&d->free_resources);
    d->next_global_name = 1; wl_array_init(&d->shm_formats);
    return d;
}
static void socket_destroy(struct server_socket *s) {
    if (s->source) wl_event_source_remove(s->source); else if (s->fd >= 0) close(s->fd);
    if (s->path[0]) unlink(s->path);
    if (s->lock_fd >= 0) close(s->lock_fd);
    if (s->lock_path[0]) unlink(s->lock_path);
    free(s);
}
void wl_display_destroy(struct wl_display *d) {
    final_emit(&d->destroy_listeners, d);
    struct server_socket *s, *sn; wl_list_for_each_safe(s, sn, &d->sockets, link) socket_destroy(s);
    wl_event_source_remove(d->terminate_source);
    wl_event_loop_destroy(d->loop);
    struct wl_global *g, *gn; wl_list_for_each_safe(g, gn, &d->globals, link) free(g);
    struct wl_resource *r, *rn; wl_list_for_each_safe(r, rn, &d->free_resources, link) free(r);
    wl_array_release(&d->shm_formats); free(d);
}
struct wl_event_loop *wl_display_get_event_loop(struct wl_display *d) { return d->loop; }

static int socket_ready(int fd, uint32_t mask, void *data) {
    (void)mask;
    int client = accept4(fd, NULL, NULL, SOCK_CLOEXEC);
    if (client < 0) LOG("failed to accept: %s\n", strerror(errno));
    else if (!wl_client_create(data, client)) close(client);
    return 1;
}
int wl_display_add_socket(struct wl_display *d, const char *name) {
    struct server_socket *s = calloc(1, sizeof(*s));
    if (!s) return -1;
    s->fd = s->lock_fd = -1;
    int len = wire_socket_path(name, s->path, sizeof(s->path));
    if (len < 0) {
        if (errno == ENOENT) LOG("error: XDG_RUNTIME_DIR is invalid or not set in the environment\n");
        else LOG("error: socket path \"%s\" plus null terminator exceeds %zu bytes\n", name ? name : "", sizeof(s->path));
        free(s); return -1;
    }
    snprintf(s->lock_path, sizeof(s->lock_path), "%s.lock", s->path);
    s->lock_fd = open(s->lock_path, O_CREAT | O_CLOEXEC | O_RDWR, S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP);
    if (s->lock_fd < 0 || flock(s->lock_fd, LOCK_EX | LOCK_NB) < 0) {
        LOG("unable to %s lockfile %s\n", s->lock_fd < 0 ? "open" : "lock", s->lock_path);
        s->path[0] = s->lock_path[0] = '\0'; socket_destroy(s); return -1;
    }
    struct stat st;
    if (lstat(s->path, &st) == 0 && (st.st_mode & (S_IWUSR | S_IWGRP))) unlink(s->path);
    if ((s->fd = socket(PF_LOCAL, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0) { socket_destroy(s); return -1; }
    struct sockaddr_un addr = { .sun_family = AF_LOCAL };
    memcpy(addr.sun_path, s->path, (size_t)len + 1);
    socklen_t sz = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + (size_t)len + 1);
    if (bind(s->fd, (struct sockaddr *)&addr, sz) < 0) {
        LOG("bind() failed with error: %s\n", strerror(errno));
        s->path[0] = '\0'; socket_destroy(s); return -1;
    }
    if (listen(s->fd, 128) < 0 || !(s->source = loop_add_owned_fd(d->loop, s->fd, WL_EVENT_READABLE, socket_ready, d))) {
        socket_destroy(s); return -1;
    }
    wl_list_insert(d->sockets.prev, &s->link);
    return 0;
}
void wl_display_set_accepting(struct wl_display *d, bool accepting) {
    struct server_socket *s;
    wl_list_for_each(s, &d->sockets, link) if (s->source) wl_event_source_fd_update(s->source, accepting ? WL_EVENT_READABLE : 0);
}
void wl_display_terminate(struct wl_display *d) {
    uint64_t one = 1;
    if (write(d->terminate_fd, &one, sizeof(one)) < 0) LOG("failed to write to the termination eventfd\n");
}
void wl_display_flush_clients(struct wl_display *d) {
    struct wl_client *c, *next;
    wl_list_for_each_safe(c, next, &d->clients, link) {
        if (c->error) { wire_flush(&c->wire); destroy_client_with_error(c, "a client that could not take its events"); continue; }
        if (!c->wire.out_len) continue;
        int ret = wire_flush(&c->wire);
        if (ret < 0 && errno == EAGAIN) wl_event_source_fd_update(c->source, WL_EVENT_WRITABLE | WL_EVENT_READABLE);
        else if (ret < 0) wl_client_destroy(c);
    }
}
void wl_display_destroy_clients(struct wl_display *d) {
    struct wl_list pending; wl_list_init(&pending); wl_list_insert_list(&pending, &d->clients); wl_list_init(&d->clients);
    struct wl_client *c, *next; wl_list_for_each_safe(c, next, &pending, link) wl_client_destroy(c);
    if (!wl_list_empty(&d->clients))
        LOG("wl_display_destroy_clients: cannot destroy all clients because new ones were created by destroy callbacks\n");
}
uint32_t wl_display_get_serial(const struct wl_display *d) { return d->serial; }
uint32_t wl_display_next_serial(struct wl_display *d) { return ++d->serial; }
void wl_display_add_destroy_listener(struct wl_display *d, struct wl_listener *l) { wl_list_insert(d->destroy_listeners.prev, &l->link); }
void wl_display_set_global_filter(struct wl_display *d, wl_display_global_filter_func_t f, void *data) {
    d->global_filter = f; d->global_filter_data = data;
}
uint32_t *wl_display_add_shm_format(struct wl_display *d, uint32_t fmt) {
    uint32_t *p = wl_array_add(&d->shm_formats, sizeof(*p));
    if (p) *p = fmt;
    return p;
}
const struct wl_array *server_shm_formats(const struct wl_display *d) { return &d->shm_formats; }

struct wl_global *wl_global_create(struct wl_display *d, const struct wl_interface *iface,
        int version, void *data, wl_global_bind_func_t bind) {
    if (version < 1 || version > iface->version || d->next_global_name >= UINT32_MAX) {
        LOG("wl_global_create: invalid global '%s' version %d\n", iface->name, version);
        return NULL;
    }
    struct wl_global *g = calloc(1, sizeof(*g));
    if (!g) return NULL;
    *g = (struct wl_global){ .display = d, .name = d->next_global_name++, .interface = iface,
        .version = version, .data = data, .bind = bind };
    wl_list_insert(d->globals.prev, &g->link);
    struct wl_resource *reg;
    wl_list_for_each(reg, &d->registries, link)
        if (global_visible(reg->client, g))
            wl_resource_post_event(reg, WL_REGISTRY_GLOBAL, g->name, iface->name, (uint32_t)version);
    return g;
}
void wl_global_destroy(struct wl_global *g) {
    struct wl_resource *reg;
    wl_list_for_each(reg, &g->display->registries, link)
        if (global_visible(reg->client, g)) wl_resource_post_event(reg, WL_REGISTRY_GLOBAL_REMOVE, g->name);
    wl_list_remove(&g->link); free(g);
}
const struct wl_interface *wl_global_get_interface(const struct wl_global *g) { return g->interface; }
