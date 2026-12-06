#ifndef TOMOE_SUPPORT_COMMON_H
#define TOMOE_SUPPORT_COMMON_H

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "bus.h"

#define SUP_DBUS_NAME "org.freedesktop.DBus"
#define SUP_DBUS_PATH "/org/freedesktop/DBus"
#define SUP_DBUS_PROPS "org.freedesktop.DBus.Properties"
#define SUP_SETUP_USEC 2000000ULL
#define SUP_REQUEST_USEC 2000000ULL
#define SUP_SYSFS_INTERVAL_USEC 30000000ULL
#define SUP_POLL_MESSAGES 64U
#define SUP_POLL_BUDGET_USEC 4000ULL

static inline uint64_t sup_monotonic_usec(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0) return 0;
    if ((uint64_t)ts.tv_sec > UINT64_MAX / 1000000ULL) return UINT64_MAX;
    uint64_t s = (uint64_t)ts.tv_sec * 1000000ULL, u = (uint64_t)ts.tv_nsec / 1000ULL;
    return s > UINT64_MAX - u ? UINT64_MAX : s + u;
}

static inline uint64_t sup_deadline_after(uint64_t now, uint64_t dur) {
    return now > UINT64_MAX - dur ? UINT64_MAX : now + dur;
}

static inline int sup_timeout_ms(uint64_t best, int max_ms) {
    if (best == UINT64_MAX) return max_ms;
    uint64_t now = sup_monotonic_usec();
    if (best <= now) return 0;
    uint64_t rem = (best - now + 999ULL) / 1000ULL;
    int ms = rem > (uint64_t)INT32_MAX ? INT32_MAX : (int)rem;
    return max_ms >= 0 && ms > max_ms ? max_ms : ms;
}

static inline int sup_positive_error(int r) { return r < 0 ? -r : (r ? r : EIO); }
static inline uint64_t sup_bump_u64(uint64_t *v) { if (!++*v) *v = 1; return *v; }
static inline void sup_revision_bump(uint64_t *rev, int *chg) { sup_bump_u64(rev); *chg = 1; }
static inline int sup_bounded_string(const char *s, size_t lim) { return s && strnlen(s, lim + 1U) <= lim; }
static inline int sup_valid_unique_name(const char *s) { return sup_bounded_string(s, 255U) && s[0] == ':'; }
static inline int sup_valid_object_path(const char *s, size_t lim) { return sup_bounded_string(s, lim) && s[0] == '/'; }

static inline int sup_copy_bounded(char *dst, size_t cap, const char *src, size_t lim) {
    if (!sup_bounded_string(src, lim)) return -E2BIG;
    size_t n = strlen(src);
    if (n >= cap) return -E2BIG;
    memcpy(dst, src, n + 1U);
    return 0;
}

static inline const char *sup_trim(const char *t, const char **end_out) {
    while (*t == ' ' || (*t >= '\t' && *t <= '\r')) t++;
    const char *e = t + strlen(t);
    while (e > t && (e[-1] == ' ' || (e[-1] >= '\t' && e[-1] <= '\r'))) e--;
    *end_out = e;
    return t;
}

static inline int sup_text_equals(const char *t, const char *exp) {
    const char *e = NULL, *s = sup_trim(t, &e);
    size_t n = (size_t)(e - s);
    return n == strlen(exp) && !memcmp(s, exp, n);
}

static inline int sup_read_attribute(int dirfd, const char *name, char *out, size_t cap) {
    int fd = openat(dirfd, name, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) return -errno;
    struct stat st;
    int err = fstat(fd, &st) < 0 ? -errno : (!S_ISREG(st.st_mode) ? -EINVAL : 0);
    if (err) { close(fd); return err; }
    ssize_t n = read(fd, out, cap - 1U);
    if (n < 0) { err = -errno; close(fd); return err; }
    if (memchr(out, '\0', (size_t)n)) { close(fd); return -EBADMSG; }
    out[n] = '\0';
    if ((size_t)n == cap - 1U) {
        char extra;
        ssize_t more = read(fd, &extra, 1);
        if (more > 0) err = -E2BIG;
        else if (more < 0) err = -errno;
    }
    close(fd);
    return err;
}

struct sup_buf { char *data; size_t len, cap; };

static inline int sup_buf_append(struct sup_buf *b, const char *data, size_t len) {
    if (len > SIZE_MAX - b->len - 1U) return -E2BIG;
    size_t req = b->len + len + 1U;
    if (req > b->cap) {
        size_t cap = b->cap ? b->cap : 256U;
        while (cap < req) cap = cap > SIZE_MAX / 2U ? req : cap * 2U;
        char *d = realloc(b->data, cap);
        if (!d) return -ENOMEM;
        b->data = d;
        b->cap = cap;
    }
    memcpy(b->data + b->len, data, len);
    b->len += len;
    b->data[b->len] = '\0';
    return 0;
}

static inline int sup_buf_lit(struct sup_buf *b, const char *s) { return sup_buf_append(b, s, strlen(s)); }

static inline int sup_buf_fmt(struct sup_buf *b, const char *fmt, ...) {
    char tmp[128];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    return (n < 0 || (size_t)n >= sizeof(tmp)) ? -EOVERFLOW : sup_buf_append(b, tmp, (size_t)n);
}

static inline int sup_buf_lisp_str(struct sup_buf *b, const char *s) {
    int r = sup_buf_append(b, "\"", 1U);
    if (r < 0) return r;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if ((*p == '\\' || *p == '"') && (r = sup_buf_append(b, "\\", 1U)) < 0) return r;
        if ((r = sup_buf_append(b, (const char *)p, 1U)) < 0) return r;
    }
    return sup_buf_append(b, "\"", 1U);
}

static inline int sup_fmt_double(char out[64], double v) {
    int n = snprintf(out, 64, "%.17g", v);
    if (n < 0 || (size_t)n >= 64U) return -EOVERFLOW;
    for (int i = 0; i < n; i++)
        if (out[i] == 'e' || out[i] == 'E') out[i] = 'd';
    if (!strchr(out, 'd')) {
        if ((size_t)n + 2U >= 64U) return -EOVERFLOW;
        out[n++] = 'd'; out[n++] = '0'; out[n] = '\0';
    }
    return n;
}

static inline int sup_buf_double(struct sup_buf *b, double v) {
    char tmp[64];
    int n = sup_fmt_double(tmp, v);
    return n < 0 ? n : sup_buf_append(b, tmp, (size_t)n);
}

static inline const char *sup_snapshot_commit(char **slot, struct sup_buf *b, int rc) {
    if (rc < 0) { free(b->data); return NULL; }
    free(*slot);
    return (*slot = b->data);
}

static inline void sup_bus_slot_clear(tomoe_bus_slot **s) { if (*s) { tomoe_bus_slot_unref(*s); *s = NULL; } }
static inline void sup_bus_slots_clear(tomoe_bus_slot **s, size_t n) { for (size_t i = 0; i < n; i++) sup_bus_slot_clear(&s[i]); }
static inline void sup_bus_close(struct tomoe_bus **b) { if (*b) { tomoe_bus_close(*b); tomoe_bus_unref(*b); *b = NULL; } }
static inline int sup_bus_fd(const struct tomoe_bus *b) { return b ? tomoe_bus_fd(b) : -1; }
static inline int sup_bus_reply_is_error(tomoe_bus_message *m) { return !m || tomoe_message_error(m) != NULL; }
static inline int sup_bus_path_is(tomoe_bus_message *m, const char *p) { const char *a = tomoe_message_path(m); return a && !strcmp(a, p); }
static inline int sup_bus_sender_is(tomoe_bus_message *m, const char *s) { const char *a = tomoe_message_sender(m); return a && !strcmp(a, s); }

static inline unsigned sup_bus_mask(const struct tomoe_bus *b) {
    if (!b) return 1U;
    int ev = tomoe_bus_events(b);
    return (unsigned)((ev & POLLIN ? 1U : 0U) | (ev & POLLOUT ? 2U : 0U) | 1U);
}

typedef int (*sup_dict_cb)(tomoe_bus_message *m, const char *key, char vt, const char *vc, void *ctx);

static inline int sup_bus_walk_dict(tomoe_bus_message *m, size_t max_entries, size_t max_key,
                                    int key_err, int check_after, sup_dict_cb cb, void *ctx) {
    int r = tomoe_message_enter_container(m, 'a', "{sv}");
    if (r < 0) return r;
    if (!r && !check_after) return -EBADMSG;
    for (size_t n = 0; ; ) {
        r = tomoe_message_enter_container(m, 'e', "sv");
        if (r <= 0) return r < 0 ? r : tomoe_message_exit_container(m);
        if (!check_after && ++n > max_entries) return -E2BIG;
        const char *key = NULL, *vc = NULL, *bc = NULL;
        char vt = 0, bt = 0;
        r = tomoe_message_read(m, "s", &key);
        if (r < 0 || !sup_bounded_string(key, max_key)) return r < 0 ? r : key_err;
        r = tomoe_message_peek_type(m, &vt, &vc);
        if (r <= 0 || vt != 'v' || !vc) return r < 0 ? r : -EBADMSG;
        if ((r = tomoe_message_enter_container(m, 'v', vc)) < 0) return r;
        r = tomoe_message_peek_type(m, &bt, &bc);
        if (r <= 0) return r < 0 ? r : -EBADMSG;
        if ((r = cb(m, key, bt, bc, ctx)) < 0) return r;
        if (r == 0 && (r = tomoe_message_skip(m, NULL)) < 0) return r;
        if ((r = tomoe_message_exit_container(m)) < 0) return r;
        if ((r = tomoe_message_exit_container(m)) < 0) return r;
        if (check_after && ++n > max_entries) return -E2BIG;
    }
}

static inline int sup_bus_read_str_array(tomoe_bus_message *m, size_t max_entries, size_t max_len,
                                         int req_enter, const char *const *keys, size_t nkeys, unsigned *mask) {
    int r = tomoe_message_enter_container(m, 'a', "s");
    if (r < 0) return r;
    if (req_enter && !r) return -EBADMSG;
    for (size_t n = 0; ; ) {
        const char *s = NULL;
        r = tomoe_message_read(m, "s", &s);
        if (r <= 0) return r < 0 ? r : tomoe_message_exit_container(m);
        if (++n > max_entries || !sup_bounded_string(s, max_len)) return -E2BIG;
        if (mask) for (size_t i = 0; i < nkeys; i++) if (!strcmp(s, keys[i])) { *mask |= 1U << i; break; }
    }
}

static inline int sup_bus_parse_owner_change(tomoe_bus_message *m, const char *exp,
                                             const char **name_out, const char **old_out, const char **new_out) {
    if (!sup_bus_path_is(m, SUP_DBUS_PATH) || !sup_bus_sender_is(m, SUP_DBUS_NAME)) return 0;
    const char *name = NULL, *old_o = NULL, *new_o = NULL;
    if (tomoe_message_read(m, "sss", &name, &old_o, &new_o) < 0 || !name) return 0;
    if (exp && strcmp(name, exp)) return 0;
    if ((old_o && *old_o && !sup_valid_unique_name(old_o)) ||
        (new_o && *new_o && !sup_valid_unique_name(new_o))) return 0;
    if (name_out) *name_out = name;
    *old_out = old_o;
    *new_out = new_o;
    return 1;
}

static inline void sup_bus_poll_drain(struct tomoe_bus **bus, void (*on_step)(void *),
                                      void (*on_err)(void *, int), int (*stopped)(void *), void *ctx) {
    uint64_t start = sup_monotonic_usec();
    for (size_t n = 0; *bus && n < SUP_POLL_MESSAGES; ) {
        uint64_t now = sup_monotonic_usec();
        if (now >= start && now - start >= SUP_POLL_BUDGET_USEC) break;
        int r = tomoe_bus_process(*bus);
        if (r < 0) { if (r != -EAGAIN && r != -EINTR) on_err(ctx, r); break; }
        if (!r) break;
        n++;
        if (stopped && stopped(ctx)) break;
        if (on_step) on_step(ctx);
    }
}

struct sup_call { struct sup_call *next; tomoe_bus_slot *slot; uint64_t deadline_usec; };

static inline void sup_call_remove(struct sup_call **h, size_t *cnt, struct sup_call *c) {
    while (*h && *h != c) h = &(*h)->next;
    if (*h) { *h = c->next; if (*cnt) (*cnt)--; }
}

static inline void sup_call_clear(struct sup_call **h, size_t *cnt) {
    for (struct sup_call *c = *h, *next; c; c = next) { next = c->next; sup_bus_slot_clear(&c->slot); free(c); }
    *h = NULL; *cnt = 0;
}

static inline uint64_t sup_call_min_deadline(const struct sup_call *h, uint64_t best) {
    for (; h; h = h->next) if (h->deadline_usec < best) best = h->deadline_usec;
    return best;
}

static inline int sup_bus_queue_call(struct tomoe_bus *bus, int blocked, struct sup_call **h,
                                     size_t *cnt, size_t max_p, struct sup_call *c, int save_slot,
                                     const char *dest, const char *path, const char *iface, const char *member,
                                     int (*cb)(tomoe_bus_message *, void *), const char *types, ...) {
    if (!bus || blocked || *cnt >= max_p) { free(c); return -ENOSPC; }
    c->deadline_usec = sup_deadline_after(sup_monotonic_usec(), SUP_REQUEST_USEC);
    c->next = *h; *h = c; (*cnt)++;
    va_list ap;
    va_start(ap, types);
    int r = tomoe_bus_call_asyncv(bus, save_slot ? &c->slot : NULL, dest, path, iface, member, cb, c, types, ap);
    va_end(ap);
    if (r < 0) { sup_call_remove(h, cnt, c); free(c); }
    return r;
}

#endif
