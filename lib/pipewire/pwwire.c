#define _GNU_SOURCE

#include "pipewire.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

void pww_build_init(struct pww_build *b, uint8_t *data, uint32_t cap) {
    *b = (struct pww_build){ .data = data, .cap = cap };
}
static uint8_t *pww_alloc(struct pww_build *b, uint32_t size) {
    if (b->fail || (uint64_t)b->off + size > b->cap) { b->fail = 1; return NULL; }
    uint8_t *p = b->data + b->off; b->off += size;
    return p;
}
void pww_build_bytes(struct pww_build *b, const void *data, uint32_t size) {
    uint8_t *p = pww_alloc(b, size); if (p && size) memcpy(p, data, size);
}
void pww_build_zero(struct pww_build *b, uint32_t size) {
    uint8_t *p = pww_alloc(b, size); if (p && size) memset(p, 0, size);
}
void pww_build_u32(struct pww_build *b, uint32_t v) { pww_build_bytes(b, &v, 4); }
void pww_build_u64(struct pww_build *b, uint64_t v) { pww_build_bytes(b, &v, 8); }
void pww_build_align(struct pww_build *b) { if (!b->fail) pww_build_zero(b, (8 - (b->off & 7)) & 7u); }

void pww_pod_begin(struct pww_build *b, struct pww_frame *f) { f->off = b->off; pww_build_zero(b, 8); }
void pww_pod_end(struct pww_build *b, struct pww_frame *f, uint32_t type) {
    if (b->fail) return;
    uint32_t hdr[2] = { b->off - f->off - 8, type };
    memcpy(b->data + f->off, hdr, 8);
    pww_build_align(b);
}
static void pod_val(struct pww_build *b, uint32_t type, const void *val, uint32_t size) {
    struct pww_frame f; pww_pod_begin(b, &f); pww_build_bytes(b, val, size); pww_pod_end(b, &f, type);
}
static void pod_array(struct pww_build *b, uint32_t et, uint32_t es, const void *v, uint32_t n) {
    struct pww_frame f; pww_pod_begin(b, &f);
    uint32_t hdr[2] = { es, et }; pww_build_bytes(b, hdr, 8); pww_build_bytes(b, v, n * es);
    pww_pod_end(b, &f, SPA_TYPE_ARRAY);
}
static void pod_choice(struct pww_build *b, uint32_t ch, uint32_t et, uint32_t es, const void *v, uint32_t n) {
    struct pww_frame f; pww_pod_begin(b, &f);
    uint32_t hdr[4] = { ch, 0, es, et }; pww_build_bytes(b, hdr, 16); pww_build_bytes(b, v, n * es);
    pww_pod_end(b, &f, SPA_TYPE_CHOICE);
}
void pww_pod_bool(struct pww_build *b, int v) { uint32_t u = v ? 1 : 0; pod_val(b, SPA_TYPE_BOOL, &u, 4); }
void pww_pod_id(struct pww_build *b, uint32_t v) { pod_val(b, SPA_TYPE_ID, &v, 4); }
void pww_pod_int(struct pww_build *b, int32_t v) { pod_val(b, SPA_TYPE_INT, &v, 4); }
void pww_pod_long(struct pww_build *b, int64_t v) { pod_val(b, SPA_TYPE_LONG, &v, 8); }
void pww_pod_fd(struct pww_build *b, int64_t v) { pod_val(b, SPA_TYPE_FD, &v, 8); }
void pww_pod_float(struct pww_build *b, float v) { pod_val(b, SPA_TYPE_FLOAT, &v, 4); }
void pww_pod_rectangle(struct pww_build *b, uint32_t w, uint32_t h) { uint32_t r[2] = { w, h }; pod_val(b, SPA_TYPE_RECTANGLE, r, 8); }
void pww_pod_fraction(struct pww_build *b, uint32_t n, uint32_t d) { uint32_t f[2] = { n, d }; pod_val(b, SPA_TYPE_FRACTION, f, 8); }
void pww_pod_array_floats(struct pww_build *b, const float *v, uint32_t n) { pod_array(b, SPA_TYPE_FLOAT, 4, v, n); }
void pww_pod_array_ids(struct pww_build *b, const uint32_t *v, uint32_t n) { pod_array(b, SPA_TYPE_ID, 4, v, n); }
void pww_pod_choice_int(struct pww_build *b, uint32_t c, const int32_t *v, uint32_t n) { pod_choice(b, c, SPA_TYPE_INT, 4, v, n); }
void pww_pod_choice_long(struct pww_build *b, uint32_t c, const int64_t *v, uint32_t n) { pod_choice(b, c, SPA_TYPE_LONG, 8, v, n); }
void pww_pod_choice_fraction(struct pww_build *b, uint32_t c, const uint32_t *v, uint32_t n) { pod_choice(b, c, SPA_TYPE_FRACTION, 8, v, n); }
void pww_pod_string(struct pww_build *b, const char *s) {
    struct pww_frame f; pww_pod_begin(b, &f);
    if (s) pww_build_bytes(b, s, (uint32_t)strlen(s));
    pww_build_zero(b, 1); pww_pod_end(b, &f, SPA_TYPE_STRING);
}
void pww_pod_struct_begin(struct pww_build *b, struct pww_frame *f) { pww_pod_begin(b, f); }
void pww_pod_struct_end(struct pww_build *b, struct pww_frame *f) { pww_pod_end(b, f, SPA_TYPE_STRUCT); }
void pww_pod_object_begin(struct pww_build *b, struct pww_frame *f, uint32_t type, uint32_t id) {
    pww_pod_begin(b, f); pww_build_u32(b, type); pww_build_u32(b, id);
}
void pww_pod_object_end(struct pww_build *b, struct pww_frame *f) { pww_pod_end(b, f, SPA_TYPE_OBJECT); }
void pww_pod_prop(struct pww_build *b, uint32_t key, uint32_t flags) { pww_build_u32(b, key); pww_build_u32(b, flags); }
void pww_pod_prop_id(struct pww_build *b, uint32_t k, uint32_t v) { pww_pod_prop(b, k, 0); pww_pod_id(b, v); }
void pww_pod_prop_int(struct pww_build *b, uint32_t k, int32_t v) { pww_pod_prop(b, k, 0); pww_pod_int(b, v); }
void pww_pod_prop_float(struct pww_build *b, uint32_t k, float v) { pww_pod_prop(b, k, 0); pww_pod_float(b, v); }
void pww_pod_prop_bool(struct pww_build *b, uint32_t k, int v) { pww_pod_prop(b, k, 0); pww_pod_bool(b, v); }
void pww_pod_prop_long(struct pww_build *b, uint32_t k, int64_t v) { pww_pod_prop(b, k, 0); pww_pod_long(b, v); }
void pww_pod_prop_long_flags(struct pww_build *b, uint32_t k, uint32_t fl, int64_t v) { pww_pod_prop(b, k, fl); pww_pod_long(b, v); }
void pww_pod_prop_rectangle(struct pww_build *b, uint32_t k, uint32_t w, uint32_t h) { pww_pod_prop(b, k, 0); pww_pod_rectangle(b, w, h); }
void pww_pod_prop_fraction(struct pww_build *b, uint32_t k, uint32_t n, uint32_t d) { pww_pod_prop(b, k, 0); pww_pod_fraction(b, n, d); }
void pww_pod_prop_array_ids(struct pww_build *b, uint32_t k, const uint32_t *v, uint32_t n) { pww_pod_prop(b, k, 0); pww_pod_array_ids(b, v, n); }
void pww_pod_prop_array_floats(struct pww_build *b, uint32_t k, const float *v, uint32_t n) { pww_pod_prop(b, k, 0); pww_pod_array_floats(b, v, n); }
void pww_pod_prop_choice_int(struct pww_build *b, uint32_t k, uint32_t c, const int32_t *v, uint32_t n) { pww_pod_prop(b, k, 0); pww_pod_choice_int(b, c, v, n); }
void pww_pod_prop_choice_long(struct pww_build *b, uint32_t k, uint32_t fl, uint32_t c, const int64_t *v, uint32_t n) { pww_pod_prop(b, k, fl); pww_pod_choice_long(b, c, v, n); }
void pww_pod_prop_choice_fraction(struct pww_build *b, uint32_t k, uint32_t c, const uint32_t *v, uint32_t n) { pww_pod_prop(b, k, 0); pww_pod_choice_fraction(b, c, v, n); }
void pww_build_raw_pod(struct pww_build *b, const void *pod, size_t len) { pww_build_bytes(b, pod, (uint32_t)len); pww_build_align(b); }

void pww_parse_init(struct pww_parse *p, const void *data, size_t size) { *p = (struct pww_parse){ .data = data, .size = size }; }
void pww_parse_align(struct pww_parse *p) {
    size_t rem = p->off & 7u;
    if (rem) { size_t pad = 8u - rem; p->off = pad > SIZE_MAX - p->off ? SIZE_MAX : p->off + pad; }
}
const uint8_t *pww_parse_pod(struct pww_parse *p, uint32_t *type, uint32_t *body) {
    if (p->fail || p->off > p->size || p->size - p->off < 8) { p->fail = 1; return NULL; }
    const uint8_t *pod = p->data + p->off;
    uint32_t size; memcpy(&size, pod, 4);
    if (size > p->size - p->off - 8) { p->fail = 1; return NULL; }
    if (type) memcpy(type, pod + 4, 4);
    if (body) *body = size;
    p->off += 8 + (size_t)size;
    pww_parse_align(p);
    return pod;
}
int pww_parse_typed(struct pww_parse *p, uint32_t want, void *out, size_t n) {
    uint32_t type, body;
    const uint8_t *pod = pww_parse_pod(p, &type, &body);
    if (!pod || type != want || body < n) return -1;
    memcpy(out, pod + 8, n);
    return 0;
}
int pww_parse_int(struct pww_parse *p, uint32_t *v) { return pww_parse_typed(p, SPA_TYPE_INT, v, 4); }
int pww_parse_id(struct pww_parse *p, uint32_t *v) { return pww_parse_typed(p, SPA_TYPE_ID, v, 4); }
int pww_parse_fd(struct pww_parse *p, int64_t *v) { return pww_parse_typed(p, SPA_TYPE_FD, v, 8); }
int pww_parse_string(struct pww_parse *p, const char **s, uint32_t *len) {
    uint32_t type, body;
    const uint8_t *pod = pww_parse_pod(p, &type, &body);
    if (!pod || type != SPA_TYPE_STRING || !body) return -1;
    *s = (const char *)(pod + 8); *len = body;
    return 0;
}
int pww_parse_dict(struct pww_parse *p) {
    uint32_t n, len; const char *s;
    if (pww_parse_int(p, &n) || n > 256) return -1;
    for (uint32_t i = 0; i < n; i++)
        if (pww_parse_string(p, &s, &len) || pww_parse_string(p, &s, &len)) return -1;
    return 0;
}
int pww_parse_nested_dict(struct pww_parse *p) {
    uint32_t type, body;
    const uint8_t *pod = pww_parse_pod(p, &type, &body);
    if (!pod || type != SPA_TYPE_STRUCT) return -1;
    struct pww_parse q; pww_parse_init(&q, pod + 8, body);
    return (pww_parse_dict(&q) || q.fail) ? -1 : 0;
}
int pww_parse_pod_object(struct pww_parse *p, uint32_t *type, uint32_t *id) {
    uint32_t ptype, body;
    const uint8_t *pod = pww_parse_pod(p, &ptype, &body);
    if (!pod || ptype != SPA_TYPE_OBJECT || body < 8) return -1;
    memcpy(type, pod + 8, 4); memcpy(id, pod + 12, 4);
    return 0;
}
int pww_socket_path(char *path, size_t size) {
    const char *remote = getenv("PIPEWIRE_REMOTE");
    if (!remote || !*remote) remote = "pipewire-0";
    if (remote[0] == '/') {
        if (strlen(remote) >= size) return -ENAMETOOLONG;
        strcpy(path, remote); return 0;
    }
    const char *rt = getenv("PIPEWIRE_RUNTIME_DIR");
    if (!rt || !*rt) rt = getenv("XDG_RUNTIME_DIR");
    if (!rt || !*rt) return -EINVAL;
    return (size_t)snprintf(path, size, "%s/%s", rt, remote) >= size ? -ENAMETOOLONG : 0;
}
static int pww_connect_flags(struct pww *w, int nonblock) {
    char path[PATH_MAX];
    int res = pww_socket_path(path, sizeof(path));
    if (res < 0) return res;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | (nonblock ? SOCK_NONBLOCK : 0), 0);
    if (fd < 0) return -errno;
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    if (strlen(path) >= sizeof(addr.sun_path)) { close(fd); return -ENAMETOOLONG; }
    strcpy(addr.sun_path, path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        int err = errno;
        if (nonblock && err == EINPROGRESS) { w->fd = fd; w->connecting = 1; return 0; }
        close(fd); return err == ENOENT ? -EHOSTDOWN : -err;
    }
    if (!nonblock) { int fl = fcntl(fd, F_GETFL); if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK); }
    w->fd = fd; w->connecting = 0;
    return 0;
}
int pww_connect(struct pww *w) { return pww_connect_flags(w, 0); }
int pww_connect_nb(struct pww *w) { return pww_connect_flags(w, 1); }

int pww_flush(struct pww *w) {
    if (w->fd < 0) return -ENOTCONN;
    if (w->connecting) {
        struct pollfd p = { .fd = w->fd, .events = POLLOUT };
        int r = poll(&p, 1, 0);
        if (r <= 0) return r < 0 && errno != EINTR ? -errno : 0;
        int err = 0; socklen_t len = sizeof(err);
        if (getsockopt(w->fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0) return -errno;
        if (err) return -err;
        w->connecting = 0;
    }
    while (w->out_off < w->out_len) {
        ssize_t n = send(w->fd, w->out + w->out_off, w->out_len - w->out_off, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0) { if (errno == EINTR) continue; return (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -errno; }
        if (!n) return -EPIPE;
        w->out_off += (size_t)n;
    }
    w->out_off = w->out_len = 0;
    return 0;
}
void pww_unmap(struct pww *w, void *addr) {
    if (!addr) return;
    for (size_t i = 0; i < w->n_maps; i++) {
        if ((uint8_t *)w->maps[i].ptr + w->maps[i].delta != (uint8_t *)addr) continue;
        munmap(w->maps[i].ptr, w->maps[i].len);
        w->maps[i] = w->maps[--w->n_maps]; return;
    }
}
void pww_unmap_owner(struct pww *w, int owner) {
    for (size_t i = 0; i < w->n_maps;) {
        if (w->maps[i].keep || w->maps[i].owner != owner) { i++; continue; }
        munmap(w->maps[i].ptr, w->maps[i].len);
        w->maps[i] = w->maps[--w->n_maps];
    }
}
void pww_unmap_all(struct pww *w) {
    for (size_t i = 0; i < w->n_maps; i++) munmap(w->maps[i].ptr, w->maps[i].len);
    w->n_maps = 0;
}
void pww_mem_clear(struct pww *w) {
    for (size_t i = 0; i < w->n_mem; i++) if (w->mem[i].fd >= 0) close(w->mem[i].fd);
    w->n_mem = 0;
}
int pww_mem_add(struct pww *w, uint32_t id, int fd) {
    for (size_t i = 0; i < w->n_mem; i++) {
        if (w->mem[i].id != id) continue;
        if (w->mem[i].fd >= 0) close(w->mem[i].fd);
        w->mem[i].fd = fd; return 0;
    }
    if (w->n_mem >= PWW_MAX_MEM) return -ENOSPC;
    w->mem[w->n_mem++] = (struct pww_mem){ .id = id, .fd = fd };
    return 0;
}
int pww_mem_fd(struct pww *w, uint32_t id) {
    for (size_t i = 0; i < w->n_mem; i++) if (w->mem[i].id == id) return w->mem[i].fd;
    return -1;
}
int pww_mem_remove(struct pww *w, uint32_t id) {
    for (size_t i = 0; i < w->n_mem; i++) {
        if (w->mem[i].id != id) continue;
        if (w->mem[i].fd >= 0) close(w->mem[i].fd);
        w->mem[i] = w->mem[--w->n_mem]; return 0;
    }
    return -ENOENT;
}
void *pww_map_fd(struct pww *w, int fd, uint32_t offset, uint32_t size, int keep, int owner) {
    if (fd < 0 || !size || w->n_maps >= PWW_MAX_MAPS) return NULL;
    static size_t page;
    if (!page) { long p = sysconf(_SC_PAGESIZE); page = p > 0 ? (size_t)p : 4096; }
    size_t start = offset & ~(page - 1), delta = offset - start, len = (delta + size + page - 1) & ~(page - 1);
    void *ptr = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)start);
    if (ptr == MAP_FAILED) return NULL;
    w->maps[w->n_maps++] = (struct pww_map){ .ptr = ptr, .delta = delta, .len = len, .keep = keep, .owner = owner };
    return (uint8_t *)ptr + delta;
}
int pww_map_mem(struct pww *w, uint32_t id, uint32_t offset, uint32_t size, int keep, int owner, void **out, size_t *outsize) {
    int fd = pww_mem_fd(w, id);
    if (fd < 0) return -ENODEV;
    void *ptr = pww_map_fd(w, fd, offset, size, keep, owner);
    if (!ptr) return -ENOMEM;
    *out = ptr; if (outsize) *outsize = size;
    return 0;
}
static int grow_buf(uint8_t **buf, size_t *cap, size_t need, size_t max, size_t init) {
    if (need <= *cap) return 0;
    size_t c = *cap ? *cap : init;
    while (c < need) c = c > max / 2u ? max : c * 2u;
    uint8_t *p = realloc(*buf, c);
    if (!p) return -ENOMEM;
    *buf = p; *cap = c;
    return 0;
}
int pww_send_message_fds(struct pww *w, uint32_t id, uint32_t opcode, struct pww_build *b, const int *fds, uint32_t n_fds) {
    if (b->fail || b->off > 0xffffffu || b->off > PWW_BUILD) return -ENOSPC;
    if (n_fds > PWW_MAX_FDS) return -EINVAL;
    uint32_t size = b->off, header[4] = { id, (opcode << 24) | size, w->seq, n_fds };
    size_t total = sizeof(header) + (size_t)size, sent = 0;
    _Alignas(struct cmsghdr) char control[CMSG_SPACE(PWW_MAX_FDS * sizeof(int))];
    struct iovec iov[2];
    struct msghdr msg = { .msg_iov = iov };
    if (n_fds > 0) {
        size_t clen = CMSG_SPACE(n_fds * sizeof(int));
        memset(control, 0, clen);
        msg.msg_control = control; msg.msg_controllen = clen;
        struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
        cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(n_fds * sizeof(int));
        memcpy(CMSG_DATA(cm), fds, n_fds * sizeof(int));
    }
    while (sent < total) {
        if (sent < sizeof(header)) {
            iov[0] = (struct iovec){ (uint8_t *)header + sent, sizeof(header) - sent };
            iov[1] = (struct iovec){ b->data, size };
            msg.msg_iovlen = size ? 2 : 1;
        } else {
            iov[0] = (struct iovec){ b->data + (sent - sizeof(header)), total - sent };
            msg.msg_iovlen = 1;
        }
        ssize_t n = sendmsg(w->fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd p = { .fd = w->fd, .events = POLLOUT };
                if (poll(&p, 1, 1000) <= 0) return -ETIMEDOUT;
                continue;
            }
            return -errno;
        }
        if (!n) return -EPIPE;
        msg.msg_control = NULL; msg.msg_controllen = 0;
        sent += (size_t)n;
    }
    w->seq = (w->seq + 1) & 0x3fffffffu;
    return 0;
}
int pww_send_message(struct pww *w, uint32_t id, uint32_t opcode, struct pww_build *b) {
    return pww_send_message_fds(w, id, opcode, b, NULL, 0);
}
void pww_message_begin(struct pww_build *b, struct pww_frame *root, uint8_t *storage) {
    pww_build_init(b, storage, PWW_BUILD); pww_pod_struct_begin(b, root);
}
int pww_message_send(struct pww *w, struct pww_build *b, struct pww_frame *root, uint32_t id, uint32_t opcode) {
    pww_pod_struct_end(b, root); return pww_send_message(w, id, opcode, b);
}
int pww_send_nb(struct pww *w, uint32_t id, uint32_t opcode, struct pww_build *b) {
    if (b->fail || b->off > 0xffffffu || b->off > PWW_BUILD) return -ENOSPC;
    if (w->fd < 0) return -ENOTCONN;
    uint32_t size = b->off, header[4] = { id, (opcode << 24) | size, w->seq, 0 };
    size_t total = sizeof(header) + (size_t)size, sent = 0;
    if (total > PWW_MAX_OUT) return -ENOBUFS;
    if (!w->connecting && w->out_off == w->out_len) {
        w->out_off = w->out_len = 0;
        struct iovec iov[2] = { { header, sizeof(header) }, { b->data, size } };
        struct msghdr msg = { .msg_iov = iov, .msg_iovlen = size ? 2 : 1 };
        ssize_t n;
        do n = sendmsg(w->fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
        while (n < 0 && errno == EINTR);
        if (n < 0) { if (errno != EAGAIN && errno != EWOULDBLOCK) return -errno; n = 0; }
        sent = (size_t)n;
    }
    if (sent < total) {
        size_t rem = total - sent, queued = w->out_len - w->out_off;
        if (rem > PWW_MAX_OUT || queued > PWW_MAX_OUT - rem) return -ENOBUFS;
        if (w->out_off && rem > w->out_cap - w->out_len) {
            if (queued) memmove(w->out, w->out + w->out_off, queued);
            w->out_len = queued; w->out_off = 0;
        }
        int rc = grow_buf(&w->out, &w->out_cap, w->out_len + rem, PWW_MAX_OUT, 4096u);
        if (rc < 0) return rc;
        if (sent < sizeof(header)) {
            size_t hrem = sizeof(header) - sent;
            memcpy(w->out + w->out_len, (const uint8_t *)header + sent, hrem); w->out_len += hrem;
            if (size) { memcpy(w->out + w->out_len, b->data, size); w->out_len += size; }
        } else {
            memcpy(w->out + w->out_len, b->data + (sent - sizeof(header)), rem); w->out_len += rem;
        }
    }
    w->seq = (w->seq + 1) & 0x3fffffffu;
    return 0;
}
int pww_message_send_nb(struct pww *w, struct pww_build *b, struct pww_frame *root, uint32_t id, uint32_t opcode) {
    pww_pod_struct_end(b, root); return pww_send_nb(w, id, opcode, b);
}
static int pww_parse_messages_limit(struct pww *w, pww_dispatch dispatch, void *data, size_t max_msgs, size_t *done) {
    size_t off = 0;
    int ret = 0;
    while (w->in_len - off >= PWW_HEADER) {
        if (max_msgs && *done >= max_msgs) { ret = 1; break; }
        uint32_t hdr[4]; memcpy(hdr, w->in + off, 16);
        uint32_t id = hdr[0], size = hdr[1] & 0xffffffu, opcode = hdr[1] >> 24, nfds = hdr[3];
        if (size > PWW_MAX_MESSAGE || nfds > PWW_MAX_FDS) { ret = -EPROTO; break; }
        if (w->in_len - off < PWW_HEADER + (size_t)size || nfds > w->n_fds) break;
        struct pww_parse outer, p;
        pww_parse_init(&outer, w->in + off + PWW_HEADER, size);
        uint32_t outer_type = 0, outer_body = 0;
        const uint8_t *outer_pod = pww_parse_pod(&outer, &outer_type, &outer_body);
        if (!outer_pod || outer_type != SPA_TYPE_STRUCT) { ret = -EPROTO; break; }
        pww_parse_init(&p, outer_pod + 8, outer_body);
        int res = dispatch(data, id, opcode, &p);
        if (nfds) {
            for (uint32_t i = 0; i < nfds; i++) if (w->fds[i] >= 0) close(w->fds[i]);
            memmove(w->fds, w->fds + nfds, (w->n_fds - nfds) * sizeof(int));
            w->n_fds -= nfds;
        }
        off += PWW_HEADER + size;
        if (done) (*done)++;
        if (res < 0) { ret = res; break; }
    }
    if (off) {
        size_t rem = w->in_len - off;
        if (rem) memmove(w->in, w->in + off, rem);
        w->in_len = rem;
    }
    return ret;
}
int pww_parse_messages(struct pww *w, pww_dispatch dispatch, void *data) {
    return pww_parse_messages_limit(w, dispatch, data, 0, NULL);
}
int pww_recv_budget(struct pww *w, pww_dispatch dispatch, void *data, size_t max_msgs, size_t max_bytes) {
    size_t done = 0, total_bytes = 0;
    if (w->in_len >= PWW_HEADER) {
        int res = pww_parse_messages_limit(w, dispatch, data, max_msgs, &done);
        if (res) return res;
    }
    for (;;) {
        if ((max_msgs && done >= max_msgs) || (max_bytes && total_bytes >= max_bytes)) return 1;
        size_t want = 65536u;
        if (max_bytes && max_bytes - total_bytes < want) want = max_bytes - total_bytes;
        if (w->in_len >= PWW_MAX_IN) return -EMSGSIZE;
        if (want > PWW_MAX_IN - w->in_len) want = PWW_MAX_IN - w->in_len;
        int rc = grow_buf(&w->in, &w->in_cap, w->in_len + want, PWW_MAX_IN, 65536u);
        if (rc < 0) return rc;
        _Alignas(struct cmsghdr) char control[CMSG_SPACE(PWW_MAX_FDS * sizeof(int))];
        struct iovec iov = { w->in + w->in_len, want };
        struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
        ssize_t n = recvmsg(w->fd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        if (n < 0) { if (errno == EINTR) continue; return (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -errno; }
        if (!n) return -EPIPE;
        total_bytes += (size_t)n; w->in_len += (size_t)n;
        int overflow = 0;
        for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
            if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS || cm->cmsg_len < CMSG_LEN(0)) continue;
            size_t count = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            const unsigned char *cdata = CMSG_DATA(cm);
            for (size_t i = 0; i < count; i++) {
                int fd; memcpy(&fd, cdata + i * sizeof(int), sizeof(int));
                if (w->n_fds >= PWW_MAX_FDS) { close(fd); overflow = 1; } else w->fds[w->n_fds++] = fd;
            }
        }
        if (overflow || (msg.msg_flags & MSG_CTRUNC)) return -EMSGSIZE;
        int res = pww_parse_messages_limit(w, dispatch, data, max_msgs, &done);
        if (res) return res;
    }
}
int pww_recv(struct pww *w, pww_dispatch dispatch, void *data) { return pww_recv_budget(w, dispatch, data, 0, 0); }
