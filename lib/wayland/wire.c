#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "wire.h"

void wl_list_init(struct wl_list *l) { l->prev = l->next = l; }
void wl_list_insert(struct wl_list *l, struct wl_list *e) {
    e->prev = l; e->next = l->next; l->next = e; e->next->prev = e;
}
void wl_list_remove(struct wl_list *e) {
    e->prev->next = e->next; e->next->prev = e->prev; e->next = e->prev = NULL;
}
int wl_list_length(const struct wl_list *l) {
    int n = 0;
    for (const struct wl_list *e = l->next; e != l; e = e->next) n++;
    return n;
}
int wl_list_empty(const struct wl_list *l) { return l->next == l; }
void wl_list_insert_list(struct wl_list *l, struct wl_list *o) {
    if (wl_list_empty(o)) return;
    o->next->prev = l; o->prev->next = l->next; l->next->prev = o->prev; l->next = o->next;
}
void *wl_array_add(struct wl_array *a, size_t size) {
    size_t alloc = a->alloc ? a->alloc : 16;
    while (alloc < a->size + size) alloc *= 2;
    if (a->alloc < alloc) {
        if (!a->alloc && a->data) abort();
        void *data = a->alloc ? realloc(a->data, alloc) : malloc(alloc);
        if (!data) return NULL;
        a->data = data; a->alloc = alloc;
    }
    void *p = (char *)a->data + a->size;
    a->size += size;
    return p;
}
int wl_array_copy(struct wl_array *a, struct wl_array *src) {
    if (a->size < src->size) { if (!wl_array_add(a, src->size - a->size)) return -1; }
    else a->size = src->size;
    if (src->size) memcpy(a->data, src->data, src->size);
    return 0;
}
bool wire_grow(void **array, uint32_t *cap, uint32_t need, size_t size) {
    if (need <= *cap) return true;
    uint32_t next = *cap ? *cap * 2 : 16;
    while (next < need) next *= 2;
    void *grown = realloc(*array, (size_t)next * size);
    if (!grown) return false;
    *array = grown; *cap = next;
    return true;
}
int wire_socket_path(const char *name, char *buf, size_t size) {
    if (!name) name = getenv("WAYLAND_DISPLAY");
    if (!name) name = "wayland-0";
    int len;
    if (name[0] == '/') {
        len = snprintf(buf, size, "%s", name);
    } else {
        const char *rt = getenv("XDG_RUNTIME_DIR");
        if (!rt || rt[0] != '/') { errno = ENOENT; return -1; }
        len = snprintf(buf, size, "%s/%s", rt, name);
    }
    if (len < 0 || (size_t)len >= size) { errno = ENAMETOOLONG; return -1; }
    return len;
}
int wire_parse_sig(const char *s, struct wire_sig *sig) {
    int since = 0, n = 0;
    while (*s >= '0' && *s <= '9') since = since * 10 + (*s++ - '0');
    sig->since = since ? since : 1;
    for (uint8_t nul = 0; *s; s++) {
        if (*s == '?') { nul = 1; continue; }
        if (*s == 'i' || *s == 'u' || *s == 'f' || *s == 's' || *s == 'o' || *s == 'n' || *s == 'a' || *s == 'h') {
            if (n >= WIRE_MAX_ARGS) { errno = E2BIG; return -1; }
            sig->type[n] = *s; sig->nullable[n++] = nul; nul = 0;
        }
    }
    return sig->count = n;
}
bool wire_init(struct wire *w, int fd) {
    memset(w, 0, offsetof(struct wire, fds_in));
    w->fd = fd;
    w->out = malloc(WIRE_OUT_FLUSH);
    w->out_cap = w->out ? WIRE_OUT_FLUSH : 0;
    return w->out != NULL;
}
void wire_release(struct wire *w) {
    for (uint32_t i = 0; i < w->fds_in_count; i++) close(w->fds_in[(w->fds_in_head + i) % WIRE_FDS_IN]);
    for (uint32_t i = 0; i < w->fds_out_count; i++) close(w->fds_out[i]);
    free(w->out);
    w->out = NULL;
    w->fds_in_count = w->fds_out_count = w->out_len = w->out_cap = 0;
}
static int queue_fds(struct wire *w, struct msghdr *msg) {
    bool overflow = false;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(msg); c; c = CMSG_NXTHDR(msg, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
        size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        int fds[WIRE_FDS_OUT * 2];
        if (count > WIRE_FDS_OUT * 2) count = WIRE_FDS_OUT * 2;
        memcpy(fds, CMSG_DATA(c), count * sizeof(int));
        for (size_t i = 0; i < count; i++) {
            if (overflow || w->fds_in_count == WIRE_FDS_IN) { overflow = true; close(fds[i]); }
            else w->fds_in[(w->fds_in_head + w->fds_in_count++) % WIRE_FDS_IN] = fds[i];
        }
    }
    if (overflow) { errno = EOVERFLOW; return -1; }
    return 0;
}
int wire_read(struct wire *w) {
    if (w->in_start) {
        uint32_t pending = w->in_end - w->in_start;
        if (pending) memmove(w->in, w->in + w->in_start, pending);
        w->in_start = 0; w->in_end = pending;
    }
    for (;;) {
        if (w->in_end == WIRE_IN_SIZE) return (int)w->in_end;
        char control[CMSG_SPACE(WIRE_FDS_OUT * sizeof(int))];
        struct iovec iov = { w->in + w->in_end, WIRE_IN_SIZE - w->in_end };
        struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
        ssize_t len;
        do len = recvmsg(w->fd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        while (len < 0 && errno == EINTR);
        if (len == 0) return (int)w->in_end;
        if (len < 0) return (errno == EAGAIN && w->in_end > 0) ? (int)w->in_end : -1;
        if (queue_fds(w, &msg) < 0) return -1;
        w->in_end += (uint32_t)len;
    }
}
int wire_flush(struct wire *w) {
    uint32_t sent = 0;
    while (sent < w->out_len) {
        char control[CMSG_SPACE(WIRE_FDS_OUT * sizeof(int))];
        struct iovec iov = { w->out + sent, w->out_len - sent };
        struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
        if (w->fds_out_count) {
            size_t clen = CMSG_SPACE(w->fds_out_count * sizeof(int));
            memset(control, 0, clen);
            msg.msg_control = control; msg.msg_controllen = clen;
            struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
            c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS;
            c->cmsg_len = CMSG_LEN(w->fds_out_count * sizeof(int));
            memcpy(CMSG_DATA(c), w->fds_out, w->fds_out_count * sizeof(int));
        }
        ssize_t len;
        do len = sendmsg(w->fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
        while (len < 0 && errno == EINTR);
        if (len < 0) {
            if (sent) { memmove(w->out, w->out + sent, w->out_len - sent); w->out_len -= sent; }
            return -1;
        }
        for (uint32_t i = 0; i < w->fds_out_count; i++) close(w->fds_out[i]);
        w->fds_out_count = 0;
        sent += (uint32_t)len;
    }
    w->out_len = 0;
    return (int)sent;
}
int wire_take_fd(struct wire *w) {
    if (!w->fds_in_count) return -1;
    int fd = w->fds_in[w->fds_in_head];
    w->fds_in_head = (w->fds_in_head + 1) % WIRE_FDS_IN;
    w->fds_in_count--;
    return fd;
}
void wire_close_fds(const struct wire_sig *sig, const union wl_argument *args, int count) {
    for (int i = 0; i < count; i++) if (sig->type[i] == 'h' && args[i].h >= 0) close(args[i].h);
}
int wire_decode(struct wire *w, const uint32_t *p, uint32_t size, const struct wire_sig *sig,
        union wl_argument *args, struct wl_array *arrays) {
    const uint32_t *end = p + size / 4;
    p += 2;
    for (int i = 0; i < sig->count; i++) {
        char t = sig->type[i];
        if (t != 'h' && p >= end) goto fail;
        if (t == 's' || t == 'a') {
            uint32_t len = *p++, words = (len + 3) / 4;
            if ((uint32_t)(end - p) < words) goto fail;
            if (t == 's') {
                if (!len) { if (!sig->nullable[i]) goto fail; args[i].s = NULL; continue; }
                const char *s = (const char *)p;
                if (s[len - 1] != '\0' || strlen(s) != len - 1) goto fail;
                args[i].s = s;
            } else {
                arrays[i] = (struct wl_array){ .size = len, .data = (void *)p };
                args[i].a = &arrays[i];
            }
            p += words;
        } else if (t == 'h') {
            if ((args[i].h = wire_take_fd(w)) < 0) goto fail;
        } else {
            args[i].u = *p++;
            if (!args[i].u && (t == 'n' || (t == 'o' && !sig->nullable[i]))) goto fail;
        }
        continue;
    fail:
        wire_close_fds(sig, args, i);
        return -1;
    }
    return sig->count;
}
void wire_args_from_va(const struct wire_sig *sig, union wl_argument *args, va_list ap) {
    for (int i = 0; i < sig->count; i++) {
        switch (sig->type[i]) {
        case 'i': case 'f': case 'h': args[i].i = va_arg(ap, int32_t); break;
        case 'u': args[i].u = va_arg(ap, uint32_t); break;
        case 's': args[i].s = va_arg(ap, const char *); break;
        case 'o': case 'n': args[i].o = va_arg(ap, struct wl_object *); break;
        case 'a': args[i].a = va_arg(ap, struct wl_array *); break;
        }
    }
}
static uint8_t *reserve(struct wire *w, uint32_t size) {
    if (w->out_len + size > WIRE_OUT_FLUSH && w->out_len && wire_flush(w) < 0 && errno != EAGAIN) return NULL;
    if (w->out_len + size > w->out_cap) {
        uint32_t cap = w->out_cap ? w->out_cap : WIRE_OUT_FLUSH;
        while (cap < w->out_len + size) cap *= 2;
        if (cap > WIRE_OUT_LIMIT) { errno = E2BIG; return NULL; }
        uint8_t *out = realloc(w->out, cap);
        if (!out) return NULL;
        w->out = out; w->out_cap = cap;
    }
    uint8_t *at = w->out + w->out_len;
    w->out_len += size;
    return at;
}
int wire_send(struct wire *w, uint32_t id, uint32_t opcode, const struct wire_sig *sig,
        const union wl_argument *args) {
    uint32_t size = 8, slen[WIRE_MAX_ARGS];
    int fds = 0, n = sig->count;
    for (int i = 0; i < n; i++) {
        char t = sig->type[i];
        if (t == 's') { slen[i] = args[i].s ? (uint32_t)strlen(args[i].s) + 1 : 0; size += 4 + ((slen[i] + 3) & ~3u); }
        else if (t == 'a') size += 4 + (args[i].a ? ((uint32_t)args[i].a->size + 3) & ~3u : 0);
        else if (t == 'h') fds++;
        else size += 4;
    }
    if (size > WL_MAX_MESSAGE_SIZE) { errno = E2BIG; return -1; }
    if (fds && w->fds_out_count + (uint32_t)fds > WIRE_FDS_OUT && wire_flush(w) < 0) return -1;
    if (fds) {
        uint32_t first = w->fds_out_count;
        for (int i = 0; i < n; i++) {
            if (sig->type[i] != 'h') continue;
            int fd = fcntl(args[i].h, F_DUPFD_CLOEXEC, 0);
            if (fd < 0) {
                int err = errno;
                while (w->fds_out_count > first) close(w->fds_out[--w->fds_out_count]);
                errno = err;
                return -1;
            }
            w->fds_out[w->fds_out_count++] = fd;
        }
    }
    uint32_t *p = (uint32_t *)reserve(w, size);
    if (!p) return -1;
    *p++ = id;
    *p++ = size << 16 | (opcode & 0xffff);
    for (int i = 0; i < n; i++) {
        char t = sig->type[i];
        if (t == 's' || t == 'a') {
            uint32_t len = t == 's' ? slen[i] : (args[i].a ? (uint32_t)args[i].a->size : 0);
            const void *src = t == 's' ? (const void *)args[i].s : (args[i].a ? args[i].a->data : NULL);
            *p++ = len;
            if (len) { p[(len - 1) / 4] = 0; memcpy(p, src, len); p += (len + 3) / 4; }
        } else if (t != 'h') {
            *p++ = args[i].u;
        }
    }
    return 0;
}

typedef void (*call8)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
typedef void (*call22)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
    uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
    uintptr_t, uintptr_t, uintptr_t, uintptr_t);

void wire_invoke(void (*fn)(void), void *first, void *second, const struct wire_sig *sig,
        const union wl_argument *args) {
    uintptr_t v[WIRE_MAX_ARGS + 2];
    v[0] = (uintptr_t)first; v[1] = (uintptr_t)second;
    int n = sig->count;
    for (int i = 0; i < n; i++) {
        char t = sig->type[i];
        v[i + 2] = (t == 'i' || t == 'f' || t == 'h') ? (uintptr_t)(intptr_t)args[i].i :
                   t == 'u' ? args[i].u : t == 's' ? (uintptr_t)args[i].s :
                   t == 'a' ? (uintptr_t)args[i].a : (uintptr_t)args[i].o;
    }
    if (n <= 6) {
        for (int i = n + 2; i < 8; i++) v[i] = 0;
        ((call8)fn)(v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
    } else {
        for (int i = n + 2; i < WIRE_MAX_ARGS + 2; i++) v[i] = 0;
        ((call22)fn)(v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11], v[12],
            v[13], v[14], v[15], v[16], v[17], v[18], v[19], v[20], v[21]);
    }
}
bool wire_env_token(const char *env, const char *token) {
    size_t len = strlen(token);
    for (const char *p = env; p && *p;) {
        const char *comma = strchr(p, ',');
        size_t n = comma ? (size_t)(comma - p) : strlen(p);
        if (n == len && !strncmp(p, token, n)) return true;
        p = comma ? comma + 1 : NULL;
    }
    return false;
}
void wire_vlog(wl_log_func_t handler, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    if (handler) handler(fmt, ap); else vfprintf(stderr, fmt, ap);
    va_end(ap);
}
void wire_log(bool server, bool send, const struct wl_interface *interface, uint32_t id,
        const struct wl_message *message, const struct wire_sig *sig, const union wl_argument *args,
        const char *(*object_name)(void *context, uint32_t id, char *buffer, size_t size), void *context) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    unsigned long long us = (unsigned long long)now.tv_sec * 1000000ull + (unsigned long long)now.tv_nsec / 1000;
    char line[8192], name[128];
    size_t used = 0;
#define PUT(...) do { int n_ = snprintf(line + used, used < sizeof(line) ? sizeof(line) - used : 0, __VA_ARGS__); \
        if (n_ > 0) used += (size_t)n_; } while (0)
    PUT("[%7llu.%03llu] %s%s%s#%u.%s(", us / 1000 % 10000000, us % 1000, server ? "" : "{Default Queue} ",
        send ? " -> " : "", interface->name, id, message->name);
    for (int i = 0; i < sig->count; i++) {
        if (i) PUT(", ");
        switch (sig->type[i]) {
        case 'u': PUT("%u", args[i].u); break;
        case 'i': PUT("%d", args[i].i); break;
        case 'f': PUT("%.8f", wl_fixed_to_double(args[i].f)); break;
        case 's': if (args[i].s) PUT("\"%s\"", args[i].s); else PUT("nil"); break;
        case 'o': PUT("%s", object_name(context, args[i].u, name, sizeof(name))); break;
        case 'n':
            if (message->types[i]) PUT("new id %s#%u", message->types[i]->name, args[i].u);
            else PUT("new id %s", object_name(context, args[i].u, name, sizeof(name)));
            break;
        case 'a': PUT("array[%zu]", args[i].a ? args[i].a->size : 0); break;
        case 'h': PUT("fd %d", args[i].h); break;
        }
    }
    PUT(")\n");
#undef PUT
    fwrite(line, 1, used < sizeof(line) ? used : sizeof(line) - 1, stderr);
}
