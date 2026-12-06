#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include "wayland.h"
#include "wayland-client-protocol.h"
#include "wire.h"

#define SERVER_ID_START 0xff000000u

struct wl_proxy {
    const struct wl_interface *interface;
    const void *implementation;
    void *user_data;
    struct wl_display *display;
    uint32_t id, version;
    bool id_deleted;
};

struct entry { struct wl_proxy *proxy; const struct wl_interface *zombie; };

struct wl_display {
    struct wl_proxy proxy;
    struct entry *objects;
    uint32_t object_count, object_cap, *free_ids, free_count, free_cap, server_count, server_cap;
    struct wl_proxy **server_objects;
    int last_error;
    bool reading;
    struct wire wire;
};

static bool debug_client;
static void fatal(struct wl_display *d, int err) { if (!d->last_error) d->last_error = err ? err : EFAULT; }

static uint32_t take_id(struct wl_display *d, struct wl_proxy *proxy) {
    uint32_t id;
    if (d->free_count) id = d->free_ids[--d->free_count];
    else {
        if (!wire_grow((void **)&d->objects, &d->object_cap, d->object_count + 1, sizeof(*d->objects))) return 0;
        id = d->object_count++;
    }
    d->objects[id] = (struct entry){ proxy, NULL };
    return id;
}
static void free_id(struct wl_display *d, uint32_t id) {
    d->objects[id] = (struct entry){ 0 };
    if (wire_grow((void **)&d->free_ids, &d->free_cap, d->free_count + 1, sizeof(uint32_t)))
        d->free_ids[d->free_count++] = id;
}
static struct entry *lookup(struct wl_display *d, uint32_t id) {
    static struct entry none;
    if (id < SERVER_ID_START) return id < d->object_count ? &d->objects[id] : &none;
    if ((id -= SERVER_ID_START) >= d->server_count) return &none;
    none = (struct entry){ d->server_objects[id], NULL };
    return &none;
}
static struct wl_proxy *proxy_create(struct wl_proxy *factory, const struct wl_interface *iface, uint32_t ver) {
    struct wl_display *d = factory->display;
    struct wl_proxy *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    *p = (struct wl_proxy){ .interface = iface, .display = d, .version = ver, .id = take_id(d, p) };
    if (!p->id) { free(p); return NULL; }
    return p;
}
static const char *object_name(void *ctx, uint32_t id, char *buf, size_t size) {
    if (!id) return "nil";
    struct entry *e = lookup(ctx, id);
    snprintf(buf, size, "%s#%u", e->proxy ? e->proxy->interface->name : "[unknown]", id);
    return buf;
}
struct wl_proxy *wl_proxy_marshal_flags(struct wl_proxy *proxy, uint32_t opcode,
        const struct wl_interface *iface, uint32_t version, uint32_t flags, ...) {
    struct wl_display *d = proxy->display;
    const struct wl_message *m = &proxy->interface->methods[opcode];
    struct wire_sig sig;
    struct wl_proxy *created = NULL;
    if (wire_parse_sig(m->signature, &sig) < 0) { fatal(d, errno); goto done; }
    union wl_argument args[WIRE_MAX_ARGS];
    va_list ap; va_start(ap, flags); wire_args_from_va(&sig, args, ap); va_end(ap);
    for (int i = 0; i < sig.count; i++) {
        if (sig.type[i] == 'n') {
            if (!(created = proxy_create(proxy, iface, version))) goto done;
            args[i].u = created->id;
        } else if (sig.type[i] == 'o') {
            args[i].u = args[i].o ? ((struct wl_proxy *)args[i].o)->id : 0;
        }
    }
    if (d->last_error) goto done;
    if (debug_client) wire_log(false, true, proxy->interface, proxy->id, m, &sig, args, object_name, d);
    if (wire_send(&d->wire, proxy->id, opcode, &sig, args) < 0) {
        fprintf(stderr, "Error sending request for %s.%s: %s\n", proxy->interface->name, m->name, strerror(errno));
        fatal(d, errno);
    }
done:
    if (flags & WL_MARSHAL_FLAG_DESTROY) wl_proxy_destroy(proxy);
    return created;
}
void wl_proxy_destroy(struct wl_proxy *p) {
    struct wl_display *d = p->display;
    if (p->id < SERVER_ID_START) {
        if (p->id_deleted) free_id(d, p->id);
        else d->objects[p->id] = (struct entry){ NULL, p->interface };
    } else d->server_objects[p->id - SERVER_ID_START] = NULL;
    free(p);
}
int wl_proxy_add_listener(struct wl_proxy *p, void (**impl)(void), void *data) {
    if (p->implementation) { fprintf(stderr, "proxy %p already has listener\n", (void *)p); return -1; }
    p->implementation = impl; p->user_data = data;
    return 0;
}
void wl_proxy_set_user_data(struct wl_proxy *p, void *data) { p->user_data = data; }
void *wl_proxy_get_user_data(struct wl_proxy *p) { return p->user_data; }
uint32_t wl_proxy_get_version(struct wl_proxy *p) { return p->version; }
uint32_t wl_proxy_get_id(struct wl_proxy *p) { return p->id; }

static int connect_socket(const char *name) {
    struct sockaddr_un addr = { .sun_family = AF_LOCAL };
    int len = wire_socket_path(name, addr.sun_path, sizeof(addr.sun_path));
    if (len < 0) {
        if (errno == ENOENT) fprintf(stderr, "error: XDG_RUNTIME_DIR is invalid or not set in the environment.\n");
        return -1;
    }
    int fd = socket(PF_LOCAL, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    socklen_t sz = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + (size_t)len + 1);
    if (connect(fd, (struct sockaddr *)&addr, sz) < 0) { close(fd); return -1; }
    return fd;
}
struct wl_display *wl_display_connect(const char *name) {
    int fd;
    const char *env = getenv("WAYLAND_SOCKET");
    if (env) {
        char *end; int saved = errno; errno = 0;
        long val = strtol(env, &end, 10);
        if (errno || end == env || *end) return NULL;
        errno = saved; fd = (int)val;
        int flags = fcntl(fd, F_GETFD);
        if (flags == -1 && errno == EBADF) return NULL;
        if (flags != -1) fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
        unsetenv("WAYLAND_SOCKET");
    } else if ((fd = connect_socket(name)) < 0) return NULL;
    const char *dbg = getenv("WAYLAND_DEBUG");
    if (dbg && (wire_env_token(dbg, "client") || wire_env_token(dbg, "1"))) debug_client = true;
    struct wl_display *d = calloc(1, sizeof(*d));
    if (!d || !wire_init(&d->wire, fd)) { free(d); close(fd); return NULL; }
    d->proxy.interface = &wl_display_interface; d->proxy.display = d;
    take_id(d, NULL);
    if ((d->proxy.id = take_id(d, &d->proxy)) != 1) {
        wire_release(&d->wire); free(d->objects); free(d); close(fd); return NULL;
    }
    return d;
}
void wl_display_disconnect(struct wl_display *d) {
    close(d->wire.fd); wire_release(&d->wire);
    free(d->objects); free(d->free_ids); free(d->server_objects); free(d);
}
int wl_display_get_fd(struct wl_display *d) { return d->wire.fd; }
int wl_display_get_error(struct wl_display *d) { return d->last_error; }

static void protocol_error(struct wl_display *d, struct wl_proxy *obj, uint32_t code, const char *text) {
    int err = EPROTO;
    if (obj) {
        fprintf(stderr, "%s#%u: error %d: %s\n", obj->interface->name, obj->id, code, text);
        if (obj == &d->proxy) {
            err = (code == WL_DISPLAY_ERROR_INVALID_OBJECT || code == WL_DISPLAY_ERROR_INVALID_METHOD) ? EINVAL :
                  code == WL_DISPLAY_ERROR_NO_MEMORY ? ENOMEM :
                  code == WL_DISPLAY_ERROR_IMPLEMENTATION ? EPROTO : EFAULT;
        }
    } else fprintf(stderr, "[destroyed object]: error %d: %s\n", code, text);
    fatal(d, err);
}
static void delete_id(struct wl_display *d, uint32_t id) {
    if (id < SERVER_ID_START && id < d->object_count) {
        struct entry *e = &d->objects[id];
        if (e->zombie) { free_id(d, id); return; }
        if (e->proxy) { e->proxy->id_deleted = true; return; }
    }
    fprintf(stderr, "error: received delete_id for unknown id (%u)\n", id);
}
static int dispatch_one(struct wl_display *d) {
    struct wire *w = &d->wire;
    uint32_t header[2]; memcpy(header, wire_peek(w), sizeof(header));
    uint32_t id = header[0], opcode = header[1] & 0xffff, size = header[1] >> 16;
    if (size > WL_MAX_MESSAGE_SIZE) {
        fprintf(stderr, "Message length %u exceeds limit %d\n", size, WL_MAX_MESSAGE_SIZE);
        errno = E2BIG; return -1;
    }
    if (wire_pending(w) < size) return 0;
    if (size < 8) { errno = EINVAL; return -1; }
    struct entry *e = lookup(d, id);
    struct wl_proxy *proxy = e->proxy;
    if (!proxy) {
        if (e->zombie && opcode < (uint32_t)e->zombie->event_count) {
            struct wire_sig zsig;
            if (wire_parse_sig(e->zombie->events[opcode].signature, &zsig) >= 0)
                for (int i = 0; i < zsig.count; i++)
                    if (zsig.type[i] == 'h') { int fd = wire_take_fd(w); if (fd >= 0) close(fd); }
        }
        wire_consume(w, size);
        return 1;
    }
    if (opcode >= (uint32_t)proxy->interface->event_count) {
        fprintf(stderr, "interface '%s' has no event %u\n", proxy->interface->name, opcode);
        errno = EPROTO; return -1;
    }
    const struct wl_message *m = &proxy->interface->events[opcode];
    struct wire_sig sig;
    if (wire_parse_sig(m->signature, &sig) < 0) { errno = EINVAL; return -1; }
    uint32_t copy[WL_MAX_MESSAGE_SIZE / 4];
    memcpy(copy, wire_peek(w), size); wire_consume(w, size);
    union wl_argument args[WIRE_MAX_ARGS], raw[WIRE_MAX_ARGS];
    struct wl_array arrays[WIRE_MAX_ARGS];
    int count = wire_decode(w, copy, size, &sig, args, arrays);
    if (count < 0) { errno = EINVAL; return -1; }
    if (debug_client) memcpy(raw, args, (size_t)count * sizeof(raw[0]));
    for (int i = 0; i < count; i++) {
        if (sig.type[i] == 'n') {
            uint32_t cid = args[i].u;
            if (cid < SERVER_ID_START || cid - SERVER_ID_START > d->server_count) goto invalid;
            uint32_t idx = cid - SERVER_ID_START;
            if (idx == d->server_count) {
                if (!wire_grow((void **)&d->server_objects, &d->server_cap, idx + 1, sizeof(*d->server_objects))) goto invalid;
                d->server_objects[d->server_count++] = NULL;
            }
            struct wl_proxy *created = calloc(1, sizeof(*created));
            if (!created) goto invalid;
            *created = (struct wl_proxy){ .interface = m->types[i], .display = d, .version = proxy->version, .id = cid };
            d->server_objects[idx] = created; args[i].o = (struct wl_object *)created;
        } else if (sig.type[i] == 'o') {
            uint32_t obj = args[i].u;
            struct entry *t = lookup(d, obj);
            if (obj && !t->proxy && !t->zombie) {
                fprintf(stderr, "unknown object (%u), message %s(%s)\n", obj, m->name, m->signature);
                goto invalid;
            }
            if (t->proxy && m->types[i] && t->proxy->interface != m->types[i] &&
                    strcmp(t->proxy->interface->name, m->types[i]->name)) {
                fprintf(stderr, "invalid object (%u), type (%s), message %s(%s)\n", obj,
                    t->proxy->interface->name, m->name, m->signature);
                goto invalid;
            }
            args[i].o = (struct wl_object *)t->proxy;
        }
    }
    if (debug_client) wire_log(false, false, proxy->interface, proxy->id, m, &sig, raw, object_name, d);
    if (proxy == &d->proxy) {
        if (opcode == 0) protocol_error(d, (struct wl_proxy *)args[0].o, args[1].u, args[2].s);
        else if (opcode == 1) delete_id(d, args[0].u);
        return 1;
    }
    void (* const *impl)(void) = proxy->implementation;
    if (!impl) { wire_close_fds(&sig, args, count); return 1; }
    if (!impl[opcode]) { fprintf(stderr, "listener function for opcode %u of %s is NULL\n", opcode, proxy->interface->name); abort(); }
    wire_invoke(impl[opcode], proxy->user_data, proxy, &sig, args);
    return 1;
invalid:
    wire_close_fds(&sig, args, count); errno = EINVAL; return -1;
}
int wl_display_dispatch_pending(struct wl_display *d) {
    if (d->last_error) { errno = d->last_error; return -1; }
    int dispatched = 0;
    while (wire_pending(&d->wire) >= 8) {
        int r = dispatch_one(d);
        if (r < 0) { fatal(d, errno); errno = d->last_error; return -1; }
        if (!r) break;
        dispatched++;
        if (d->last_error) { errno = d->last_error; return -1; }
    }
    return dispatched;
}
int wl_display_prepare_read(struct wl_display *d) {
    uint32_t pending = wire_pending(&d->wire);
    if (pending >= 8) {
        uint32_t h[2]; memcpy(h, wire_peek(&d->wire), sizeof(h));
        if ((h[1] >> 16) <= pending) { errno = EAGAIN; return -1; }
    }
    d->reading = true;
    return 0;
}
void wl_display_cancel_read(struct wl_display *d) { d->reading = false; }

int wl_display_read_events(struct wl_display *d) {
    d->reading = false;
    if (d->last_error) { errno = d->last_error; return -1; }
    int total = wire_read(&d->wire);
    if (total == -1) { if (errno == EAGAIN) return 0; fatal(d, errno); return -1; }
    if (total == 0) { errno = EPIPE; fatal(d, errno); return -1; }
    return 0;
}
int wl_display_flush(struct wl_display *d) {
    if (d->last_error) { errno = d->last_error; return -1; }
    int ret = wire_flush(&d->wire);
    if (ret < 0 && errno != EAGAIN && errno != EPIPE) fatal(d, errno);
    return ret;
}
int wl_display_dispatch(struct wl_display *d) {
    if (wl_display_prepare_read(d) == -1) return wl_display_dispatch_pending(d);
    int ret;
    for (;;) {
        ret = wl_display_flush(d);
        if (ret != -1 || errno != EAGAIN) break;
        struct pollfd pfd = { d->wire.fd, POLLOUT, 0 };
        if (poll(&pfd, 1, -1) < 0 && errno != EINTR) { wl_display_cancel_read(d); return -1; }
    }
    if (ret < 0 && errno != EPIPE) { wl_display_cancel_read(d); return -1; }
    struct pollfd pfd = { d->wire.fd, POLLIN, 0 };
    while (poll(&pfd, 1, -1) < 0) if (errno != EINTR) { wl_display_cancel_read(d); return -1; }
    return wl_display_read_events(d) == -1 ? -1 : wl_display_dispatch_pending(d);
}
static void sync_done(void *data, struct wl_callback *cb, uint32_t serial) {
    (void)serial; *(int *)data = 1; wl_callback_destroy(cb);
}
static const struct wl_callback_listener sync_listener = { sync_done };

int wl_display_roundtrip(struct wl_display *d) {
    int done = 0, ret = 0;
    struct wl_callback *cb = wl_display_sync(d);
    if (!cb) return -1;
    wl_callback_add_listener(cb, &sync_listener, &done);
    while (!done && ret >= 0) ret = wl_display_dispatch(d);
    if (ret == -1 && !done) wl_callback_destroy(cb);
    return ret;
}
