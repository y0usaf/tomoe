#define _GNU_SOURCE

#include "bus.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

enum {
    BUS_MAX_DEPTH = 32, BUS_MAX_SIGNATURE = 256, BUS_MAX_NAME = 256,
    BUS_MAX_PATH = 4096, BUS_MAX_RULE = 1024, BUS_READ_CHUNK = 16384,
    BUS_MAX_MESSAGE = 64U * 1024U * 1024U,
    BUS_TYPE_CALL = 1, BUS_TYPE_RETURN, BUS_TYPE_ERROR, BUS_TYPE_SIGNAL,
    BUS_FIELD_PATH = 1, BUS_FIELD_INTERFACE, BUS_FIELD_MEMBER, BUS_FIELD_ERROR,
    BUS_FIELD_REPLY, BUS_FIELD_DESTINATION, BUS_FIELD_SENDER, BUS_FIELD_SIGNATURE,
    BUS_SLOT_MATCH = 0, BUS_SLOT_OBJECT, BUS_SLOT_CALL,
};

struct bus_buffer { uint8_t *data; size_t length, capacity; };
struct bus_frame { size_t end, position; const char *signature; int repeat; };
struct bus_out_frame { char type; size_t length_position, data_start; };
struct bus_rule { char *sender, *path, *path_ns, *interface, *member, *arg0, *arg0_ns; int has_type; };

struct tomoe_bus_slot {
    int refs, running, anonymous, kind, collect, done, result;
    struct tomoe_bus *bus;
    struct tomoe_bus_slot *next;
    int (*handle)(struct tomoe_bus_message *, void *);
    void *userdata;
    struct bus_rule *rule;
    char *path, *interface;
    const struct tomoe_bus_method *methods;
    const struct tomoe_bus_property *properties;
    const struct tomoe_bus_signal *signals;
    size_t method_count, property_count, signal_count;
    uint32_t serial;
    struct tomoe_bus_message *collected;
};

struct tomoe_bus {
    int refs, fd, closed, failed;
    uint64_t timeout;
    uint32_t next_serial;
    char unique[BUS_MAX_NAME];
    struct bus_buffer input, output;
    size_t input_start, output_start;
    struct tomoe_bus_slot *slots;
};

struct tomoe_bus_message {
    int refs, depth, out_depth, discard, signature_suppress, borrowed;
    struct tomoe_bus *bus;
    uint8_t type, flags;
    uint32_t serial, reply_serial;
    const char *path, *interface, *member, *destination, *error_name, *sender, *signature;
    char signature_buffer[BUS_MAX_SIGNATURE], contents[BUS_MAX_SIGNATURE], out_signature[BUS_MAX_SIGNATURE];
    uint8_t *data;
    size_t size, body_start, body_end, cursor;
    struct bus_frame frames[BUS_MAX_DEPTH];
    struct bus_buffer body;
    struct bus_out_frame out_frames[BUS_MAX_DEPTH];
};

static int dispatch_message(struct tomoe_bus *bus, struct tomoe_bus_message *m);
static int message_append_va(struct tomoe_bus_message *m, const char *sig, va_list *ap);
static int message_seal(struct tomoe_bus *bus, struct tomoe_bus_message *m);

static uint64_t monotonic_usec(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0) return 0;
    if ((uint64_t)ts.tv_sec > UINT64_MAX / 1000000ULL) return UINT64_MAX;
    uint64_t sec = (uint64_t)ts.tv_sec * 1000000ULL, us = (uint64_t)ts.tv_nsec / 1000ULL;
    return sec > UINT64_MAX - us ? UINT64_MAX : sec + us;
}
static inline uint64_t deadline_after(uint64_t now, uint64_t d) { return now > UINT64_MAX - d ? UINT64_MAX : now + d; }
static inline size_t align_up(size_t v, size_t a) { return (v + a - 1U) & ~(a - 1U); }

static int buffer_reserve(struct bus_buffer *b, size_t extra) {
    if (extra > SIZE_MAX - b->length) return -ENOMEM;
    size_t need = b->length + extra;
    if (need <= b->capacity) return 0;
    size_t cap = b->capacity ? b->capacity : 256U;
    while (cap < need) cap = cap > SIZE_MAX / 2U ? need : cap * 2U;
    uint8_t *data = realloc(b->data, cap);
    if (!data) return -ENOMEM;
    b->data = data; b->capacity = cap;
    return 0;
}
static int buffer_add(struct bus_buffer *b, const void *data, size_t len) {
    int r = buffer_reserve(b, len);
    if (r < 0) return r;
    if (len) memcpy(b->data + b->length, data, len);
    b->length += len;
    return 0;
}
static int buffer_byte(struct bus_buffer *b, uint8_t v) { return buffer_add(b, &v, 1); }
static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static int buffer_u32(struct bus_buffer *b, uint32_t v) { uint8_t d[4]; put_le32(d, v); return buffer_add(b, d, 4); }
static int buffer_zero(struct bus_buffer *b, size_t n) {
    if (!n) return 0;
    int r = buffer_reserve(b, n);
    if (r < 0) return r;
    memset(b->data + b->length, 0, n); b->length += n;
    return 0;
}
static int buffer_align_from(struct bus_buffer *b, size_t base, size_t a) {
    return buffer_zero(b, (a - ((b->length - base) & (a - 1U))) & (a - 1U));
}
static int buffer_align(struct bus_buffer *b, size_t a) { return buffer_align_from(b, 0, a); }
static int buffer_cat(struct bus_buffer *b, ...) {
    va_list ap; va_start(ap, b); int r = 0;
    for (const char *s; r >= 0 && (s = va_arg(ap, const char *)); ) r = buffer_add(b, s, strlen(s));
    va_end(ap); return r;
}
static int buffer_dbus_str(struct bus_buffer *b, const char *s, int is_sig) {
    size_t len = strlen(s);
    if (len > (is_sig ? (size_t)UINT8_MAX : (size_t)UINT32_MAX)) return -E2BIG;
    int r = is_sig ? buffer_byte(b, (uint8_t)len) : buffer_u32(b, (uint32_t)len);
    return r < 0 ? r : buffer_add(b, s, len + 1U);
}
static char *text_copy_n(const char *s, size_t len) {
    char *c = malloc(len + 1U);
    if (c) { memcpy(c, s, len); c[len] = '\0'; }
    return c;
}
static char *text_copy(const char *s) { return s ? text_copy_n(s, strlen(s)) : NULL; }

static int data_u32(const uint8_t *d, size_t pos, size_t lim, uint32_t *v) {
    if (pos > lim || lim - pos < 4U) return -EBADMSG;
    const uint8_t *b = d + pos;
    *v = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
    return 0;
}
static int data_u64(const uint8_t *d, size_t pos, size_t lim, uint64_t *v) {
    uint32_t lo, hi;
    if (data_u32(d, pos, lim, &lo) < 0 || data_u32(d, pos + 4U, lim, &hi) < 0) return -EBADMSG;
    *v = (uint64_t)lo | (uint64_t)hi << 32;
    return 0;
}
static int data_str(const uint8_t *d, size_t pos, size_t lim, int is_sig, const char **out, size_t *next) {
    uint32_t len; size_t start;
    if (is_sig) { if (pos >= lim) return -EBADMSG; len = d[pos]; start = pos + 1U; }
    else { if (data_u32(d, pos, lim, &len) < 0) return -EBADMSG; start = pos + 4U; }
    if (start > lim || len >= lim - start || d[start + len] != 0) return -EBADMSG;
    *out = (const char *)(d + start); *next = start + len + 1U;
    return 0;
}
static size_t sig_align(char t) {
    switch (t) {
    case 'y': case 'g': case 'v': return 1U;
    case 'n': case 'q': return 2U;
    case 'b': case 'i': case 'u': case 's': case 'o': case 'a': case 'h': return 4U;
    case 'x': case 't': case 'd': case 'r': case 'e': case '(': case '{': return 8U;
    default: return 0U;
    }
}
static int basic_type(char t) { return t && strchr("ybnqiuxtdsogh", t) != NULL; }
static const char *sig_after(const char *s) {
    if (!s || !*s) return NULL;
    if (basic_type(*s) || *s == 'v') return s + 1;
    if (*s == 'a') return sig_after(s + 1);
    if (*s == '(' || *s == '{') {
        char close = *s == '(' ? ')' : '}';
        const char *c = s + 1;
        while (*c && *c != close) if (!(c = sig_after(c))) return NULL;
        return *c == close ? c + 1 : NULL;
    }
    return NULL;
}
static int position_after(const uint8_t *d, size_t pos, const char *sig, size_t lim, size_t *next);

static int position_after_type(const uint8_t *d, size_t pos, const char **sig, size_t lim, size_t *next) {
    char t = **sig; size_t a = sig_align(t);
    if (!a) return -EINVAL;
    pos = align_up(pos, a);
    if (t == 's' || t == 'o' || t == 'g') {
        const char *txt; int r = data_str(d, pos, lim, t == 'g', &txt, &pos);
        if (r < 0) return r;
    } else if (t == 'v') {
        const char *inner; size_t start; int r;
        if ((r = data_str(d, pos, lim, 1, &inner, &start)) < 0 || (r = position_after(d, start, inner, lim, &pos)) < 0) return r;
    } else if (t == 'a') {
        uint32_t len;
        if (data_u32(d, pos, lim, &len) < 0) return -EBADMSG;
        (*sig)++;
        size_t ea = sig_align(**sig);
        const char *after = ea ? sig_after(*sig) : NULL;
        if (!after) return -EBADMSG;
        size_t start = align_up(pos + 4U, ea);
        if (start > lim || len > lim - start) return -EBADMSG;
        *sig = after; *next = start + len;
        return 0;
    } else if (t == '(' || t == '{') {
        char close = t == '(' ? ')' : '}';
        (*sig)++;
        while (**sig && **sig != close) { int r = position_after_type(d, pos, sig, lim, &pos); if (r < 0) return r; }
        if (**sig != close) return -EBADMSG;
        (*sig)++; *next = pos;
        return 0;
    } else if (basic_type(t)) {
        if (pos > lim || a > lim - pos) return -EBADMSG;
        pos += a;
    } else return -EBADMSG;
    (*sig)++; *next = pos;
    return 0;
}
static int position_after(const uint8_t *d, size_t pos, const char *sig, size_t lim, size_t *next) {
    if (!sig || !*sig) return -EINVAL;
    while (*sig) { int r = position_after_type(d, pos, &sig, lim, &pos); if (r < 0) return r; }
    *next = pos;
    return 0;
}
static size_t message_limit(const struct tomoe_bus_message *m) {
    return m->depth <= 0 ? m->body_end : m->frames[m->depth - 1].end;
}
static int parent_advance(struct tomoe_bus_message *m) {
    if (m->depth <= 0) return -EBADMSG;
    struct bus_frame *f = &m->frames[m->depth - 1];
    if (f->repeat) return 0;
    const char *next = f->signature ? sig_after(f->signature + f->position) : NULL;
    if (!next) return -EBADMSG;
    f->position = (size_t)(next - f->signature);
    return 0;
}
static int message_read_basic(struct tomoe_bus_message *m, char t, va_list *ap) {
    struct bus_frame *f = &m->frames[m->depth - 1];
    size_t a = sig_align(t), pos = align_up(m->cursor, a);
    if (pos >= f->end) return 0;
    if (t == 's' || t == 'o' || t == 'g') {
        const char *txt; int r = data_str(m->data, pos, f->end, t == 'g', &txt, &pos);
        if (r < 0) return r;
        *va_arg(*ap, const char **) = txt;
    } else if (t == 'y') {
        *va_arg(*ap, uint8_t *) = m->data[pos++];
    } else if (t == 'n' || t == 'q') {
        if (f->end - pos < 2U) return -EBADMSG;
        uint16_t v = (uint16_t)((uint16_t)m->data[pos] | (uint16_t)m->data[pos + 1U] << 8);
        if (t == 'n') *va_arg(*ap, int16_t *) = (int16_t)v; else *va_arg(*ap, uint16_t *) = v;
        pos += 2U;
    } else if (t == 'b' || t == 'i' || t == 'u' || t == 'h') {
        uint32_t v;
        if (data_u32(m->data, pos, f->end, &v) < 0) return -EBADMSG;
        if (t == 'b') *va_arg(*ap, int *) = v != 0;
        else if (t == 'i') *va_arg(*ap, int32_t *) = (int32_t)v;
        else *va_arg(*ap, uint32_t *) = v;
        pos += 4U;
    } else if (t == 'x' || t == 't' || t == 'd') {
        uint64_t v;
        if (data_u64(m->data, pos, f->end, &v) < 0) return -EBADMSG;
        if (t == 'x') *va_arg(*ap, int64_t *) = (int64_t)v;
        else if (t == 't') *va_arg(*ap, uint64_t *) = v;
        else memcpy(va_arg(*ap, double *), &v, 8);
        pos += 8U;
    } else return -EINVAL;
    m->cursor = pos;
    return 1;
}
static int signature_record(struct tomoe_bus_message *m, const char *text) {
    size_t len = strlen(m->out_signature), extra = strlen(text);
    if (len + extra + 1U > sizeof(m->out_signature)) return -E2BIG;
    memcpy(m->out_signature + len, text, extra + 1U);
    return 0;
}
static int message_open_container(struct tomoe_bus_message *m, char type, const char *contents) {
    if (m->out_depth >= BUS_MAX_DEPTH) return -ENOBUFS;
    if (!contents) return -EINVAL;
    struct bus_out_frame *f = &m->out_frames[m->out_depth];
    *f = (struct bus_out_frame){ .type = type };
    int r;
    if (type == 'a') {
        size_t a = sig_align(*contents);
        if (!a) return -EINVAL;
        if ((r = buffer_align(&m->body, 4U)) < 0) return r;
        f->length_position = m->body.length;
        if ((r = buffer_u32(&m->body, 0)) < 0 || (r = buffer_align(&m->body, a)) < 0) return r;
        f->data_start = m->body.length;
    } else if (type == TOMOE_BUS_STRUCT || type == TOMOE_BUS_DICT_ENTRY) {
        if ((r = buffer_align(&m->body, 8U)) < 0) return r;
    } else if (type == 'v') {
        if ((r = buffer_dbus_str(&m->body, contents, 1)) < 0) return r;
    } else return -EINVAL;
    m->out_depth++;
    if (m->signature_suppress++) return 0;
    if (type == 'v') return signature_record(m, "v");
    if (type == 'a') return (r = signature_record(m, "a")) < 0 ? r : signature_record(m, contents);
    if ((r = signature_record(m, type == TOMOE_BUS_STRUCT ? "(" : "{")) < 0 || (r = signature_record(m, contents)) < 0) return r;
    return signature_record(m, type == TOMOE_BUS_STRUCT ? ")" : "}");
}
int tomoe_message_open_container(struct tomoe_bus_message *m, char type, const char *contents) {
    if (!m) return -EINVAL;
    int r = message_open_container(m, type, contents);
    return r < 0 ? r : 1;
}
int tomoe_message_close_container(struct tomoe_bus_message *m) {
    if (!m || m->out_depth <= 0) return -EINVAL;
    struct bus_out_frame *f = &m->out_frames[--m->out_depth];
    if (m->signature_suppress > 0) m->signature_suppress--;
    if (f->type == 'a') {
        size_t len = m->body.length - f->data_start;
        if (len > UINT32_MAX) return -E2BIG;
        put_le32(m->body.data + f->length_position, (uint32_t)len);
    }
    return 1;
}
static int message_append_basic(struct tomoe_bus_message *m, char t, va_list *ap) {
    size_t a = sig_align(t);
    if (!a || !basic_type(t)) return -EINVAL;
    int r = buffer_align(&m->body, a);
    if (r < 0) return r;
    if (t == 's' || t == 'o' || t == 'g') {
        const char *v = va_arg(*ap, const char *);
        r = v ? buffer_dbus_str(&m->body, v, t == 'g') : -EINVAL;
    } else {
        uint8_t b[8]; uint64_t v = 0;
        if (t == 'y') v = (uint8_t)va_arg(*ap, int);
        else if (t == 'b') v = va_arg(*ap, int) ? 1U : 0U;
        else if (t == 'n' || t == 'q') v = (uint16_t)va_arg(*ap, int);
        else if (t == 'i' || t == 'h') v = (uint32_t)va_arg(*ap, int32_t);
        else if (t == 'u') v = va_arg(*ap, uint32_t);
        else if (t == 'x') v = (uint64_t)va_arg(*ap, int64_t);
        else if (t == 't') v = va_arg(*ap, uint64_t);
        else { double d = va_arg(*ap, double); memcpy(&v, &d, 8); }
        for (size_t i = 0; i < a; i++) b[i] = (uint8_t)(v >> (i * 8U));
        r = buffer_add(&m->body, b, a);
    }
    if (r < 0 || m->signature_suppress) return r;
    char text[2] = { t, 0 };
    return signature_record(m, text);
}
static int message_append_one(struct tomoe_bus_message *m, const char **cursor, va_list *ap) {
    char c = **cursor;
    if (!c) return -EINVAL;
    if (c == 'a' || c == '(' || c == '{' || c == 'v') {
        char sub[BUS_MAX_SIGNATURE], kind = c == '(' ? TOMOE_BUS_STRUCT : c == '{' ? TOMOE_BUS_DICT_ENTRY : c;
        const char *contents;
        if (c == 'v') { if (!(contents = va_arg(*ap, const char *))) return -EINVAL; (*cursor)++; }
        else {
            const char *after = sig_after(*cursor);
            if (!after) return -EINVAL;
            size_t len = (size_t)(after - (*cursor + 1)) - (c == 'a' ? 0U : 1U);
            if (len >= sizeof(sub)) return -E2BIG;
            memcpy(sub, *cursor + 1, len); sub[len] = '\0';
            contents = sub; *cursor = after;
        }
        int r = message_open_container(m, kind, contents);
        if (r < 0) return r;
        if (kind == 'a') {
            for (size_t n = va_arg(*ap, size_t); n--; ) {
                const char *in = contents;
                if ((r = message_append_one(m, &in, ap)) < 0) return r;
            }
        } else {
            for (const char *in = contents; *in; ) if ((r = message_append_one(m, &in, ap)) < 0) return r;
        }
        return tomoe_message_close_container(m);
    }
    int r = message_append_basic(m, c, ap);
    if (r >= 0) (*cursor)++;
    return r;
}
static int message_append_va(struct tomoe_bus_message *m, const char *sig, va_list *ap) {
    for (const char *c = sig ? sig : ""; *c; ) { int r = message_append_one(m, &c, ap); if (r < 0) return r; }
    return 0;
}
static int field_add(struct bus_buffer *fields, size_t base, uint8_t code, char type, const void *value) {
    uint8_t hdr[4] = { code, 1, (uint8_t)type, 0 };
    int r = buffer_align_from(fields, base, 8U);
    if (r >= 0) r = buffer_add(fields, hdr, 4);
    if (r >= 0) r = buffer_align_from(fields, base, sig_align(type));
    if (r < 0) return r;
    if (type == 'u') return buffer_u32(fields, *(const uint32_t *)value);
    return (type == 's' || type == 'o' || type == 'g') ? buffer_dbus_str(fields, value, type == 'g') : -EINVAL;
}
static void slot_free(struct tomoe_bus_slot *s) {
    if (s->kind == BUS_SLOT_MATCH && s->rule) {
        free(s->rule->sender); free(s->rule->path); free(s->rule->path_ns);
        free(s->rule->interface); free(s->rule->member); free(s->rule->arg0); free(s->rule->arg0_ns);
        free(s->rule);
    }
    if (s->kind == BUS_SLOT_OBJECT) { free(s->path); free(s->interface); }
    if (s->kind == BUS_SLOT_CALL && s->collected) tomoe_message_unref(s->collected);
    free(s);
}
static void slot_unlink(struct tomoe_bus_slot *s) {
    if (!s->bus) return;
    for (struct tomoe_bus_slot **c = &s->bus->slots; *c; c = &(*c)->next)
        if (*c == s) { *c = s->next; s->next = NULL; s->bus = NULL; return; }
}
static void slot_drop(struct tomoe_bus_slot *s) { slot_unlink(s); s->refs = 0; slot_free(s); }
static void slot_link(struct tomoe_bus *bus, struct tomoe_bus_slot *s) { s->bus = bus; s->next = bus->slots; bus->slots = s; }
static struct tomoe_bus_slot *slot_new(int kind) {
    struct tomoe_bus_slot *s = calloc(1, sizeof(*s));
    if (s) { s->refs = 1; s->kind = kind; }
    return s;
}
void tomoe_bus_slot_unref(struct tomoe_bus_slot *s) { if (s && !--s->refs && !s->running) slot_drop(s); }

static int hex_nibble(int ch) {
    return (ch >= '0' && ch <= '9') ? ch - '0' : (ch >= 'A' && ch <= 'F') ? ch - 'A' + 10 :
           (ch >= 'a' && ch <= 'f') ? ch - 'a' + 10 : -1;
}
static int bus_connect_socket(const char *address, int *error) {
    if (!address) { *error = EINVAL; return -1; }
    if (strncmp(address, "unix:", 5)) { *error = EOPNOTSUPP; return -1; }
    const char *cursor = address + 5, *path = NULL, *abstract = NULL;
    size_t path_len = 0, abs_len = 0;
    while (*cursor && *cursor != ';') {
        const char *end = cursor + strcspn(cursor, ",;");
        const char *eq = memchr(cursor, '=', (size_t)(end - cursor));
        if (!eq) { *error = EINVAL; return -1; }
        size_t klen = (size_t)(eq - cursor);
        if (klen == 4 && !strncmp(cursor, "path", 4)) { path = eq + 1; path_len = (size_t)(end - path); }
        else if (klen == 8 && !strncmp(cursor, "abstract", 8)) { abstract = eq + 1; abs_len = (size_t)(end - abstract); }
        if (*end != ',') break;
        cursor = end + 1;
    }
    struct sockaddr_un local = { .sun_family = AF_UNIX };
    size_t len = 0;
    if (abstract) {
        if (abs_len + 2U > sizeof(local.sun_path)) { *error = ENAMETOOLONG; return -1; }
        local.sun_path[0] = '\0'; memcpy(local.sun_path + 1, abstract, abs_len); len = abs_len + 1U;
    } else {
        if (!path || !path_len) { *error = EINVAL; return -1; }
        for (const char *s = path; s < path + path_len; s++) {
            char ch = *s;
            if (ch == '%' && s + 2 < path + path_len) {
                int hi = hex_nibble(s[1]), lo = hex_nibble(s[2]);
                if (hi < 0 || lo < 0) { *error = EINVAL; return -1; }
                ch = (char)((hi << 4) | lo); s += 2;
            }
            if (len + 1U >= sizeof(local.sun_path)) { *error = ENAMETOOLONG; return -1; }
            local.sun_path[len++] = ch;
        }
        local.sun_path[len] = '\0';
    }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) { *error = errno; return -1; }
    socklen_t alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + len);
    if (connect(fd, (struct sockaddr *)&local, alen) < 0) { *error = errno; close(fd); return -1; }
    return fd;
}
static int bus_authenticate(int fd) {
    char uid[32], line[160], resp[512];
    int len = snprintf(uid, sizeof(uid), "%u", (unsigned)getuid());
    if (len <= 0 || (size_t)len >= sizeof(uid)) return -EINVAL;
    static const char prefix[] = "\0AUTH EXTERNAL ", digits[] = "0123456789ABCDEF", begin[] = "BEGIN\r\n";
    size_t w = sizeof(prefix) - 1U, used = 0;
    memcpy(line, prefix, w);
    for (int i = 0; i < len; i++) { line[w++] = digits[(unsigned char)uid[i] >> 4]; line[w++] = digits[uid[i] & 0x0f]; }
    line[w++] = '\r'; line[w++] = '\n';
    if (write(fd, line, w) != (ssize_t)w) return -EIO;
    while (used + 1U < sizeof(resp)) {
        ssize_t n = read(fd, resp + used, sizeof(resp) - used - 1U);
        if (n < 0) { if (errno == EINTR) continue; return -errno; }
        if (!n) return -ECONNRESET;
        used += (size_t)n; resp[used] = '\0';
        if (memchr(resp, '\n', used)) break;
    }
    if (!memchr(resp, '\n', used)) return -ENOBUFS;
    if (strncmp(resp, "OK ", 3)) return -EACCES;
    return write(fd, begin, sizeof(begin) - 1U) == (ssize_t)(sizeof(begin) - 1U) ? 0 : -EIO;
}
static int bus_try_flush(struct tomoe_bus *bus) {
    while (bus->output_start < bus->output.length) {
        ssize_t n = send(bus->fd, bus->output.data + bus->output_start,
                         bus->output.length - bus->output_start, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0) { if (errno == EINTR) continue; return (errno == EAGAIN || errno == EWOULDBLOCK) ? -EAGAIN : -errno; }
        if (!n) return -EIO;
        bus->output_start += (size_t)n;
    }
    bus->output.length = bus->output_start = 0;
    return 0;
}
static int message_seal(struct tomoe_bus *bus, struct tomoe_bus_message *m) {
    if (m->out_depth) return -EBADMSG;
    if (m->discard) return 0;
    if (m->body.length > UINT32_MAX) return -E2BIG;
    if (!(m->serial = ++bus->next_serial)) m->serial = ++bus->next_serial;
    size_t start = bus->output.length, base = start + 16U;
    uint8_t fixed[16] = { 'l', m->type, m->type == BUS_TYPE_CALL ? 0 : 1, 1 };
    int r = buffer_add(&bus->output, fixed, 16);
    if (r >= 0 && m->path) r = field_add(&bus->output, base, BUS_FIELD_PATH, 'o', m->path);
    if (r >= 0 && m->interface) r = field_add(&bus->output, base, BUS_FIELD_INTERFACE, 's', m->interface);
    if (r >= 0 && m->member) r = field_add(&bus->output, base, BUS_FIELD_MEMBER, 's', m->member);
    if (r >= 0 && m->error_name) r = field_add(&bus->output, base, BUS_FIELD_ERROR, 's', m->error_name);
    if (r >= 0 && m->reply_serial) { uint32_t s = m->reply_serial; r = field_add(&bus->output, base, BUS_FIELD_REPLY, 'u', &s); }
    if (r >= 0 && m->destination) r = field_add(&bus->output, base, BUS_FIELD_DESTINATION, 's', m->destination);
    if (r >= 0 && *m->out_signature) r = field_add(&bus->output, base, BUS_FIELD_SIGNATURE, 'g', m->out_signature);
    size_t flen = bus->output.length - base;
    if (r >= 0 && flen > UINT32_MAX) r = -E2BIG;
    if (r >= 0) {
        put_le32(bus->output.data + start + 4, (uint32_t)m->body.length);
        put_le32(bus->output.data + start + 8, m->serial);
        put_le32(bus->output.data + start + 12, (uint32_t)flen);
        r = buffer_zero(&bus->output, (8U - ((16U + flen) & 7U)) & 7U);
        if (r >= 0) r = buffer_add(&bus->output, m->body.data, m->body.length);
    }
    if (r < 0) { bus->output.length = start; return r; }
    r = bus_try_flush(bus);
    return r == -EAGAIN ? 0 : r;
}
static void message_init_out(struct tomoe_bus_message *m, struct tomoe_bus *bus, uint8_t type,
        const char *dest, const char *path, const char *iface, const char *member) {
    *m = (struct tomoe_bus_message){
        .refs = 1, .depth = 1, .borrowed = 1, .bus = bus, .type = type,
        .destination = dest, .path = path, .interface = iface, .member = member,
    };
    m->signature = m->out_signature; m->frames[0].signature = m->signature_buffer;
}
struct tomoe_bus_message *tomoe_message_ref(struct tomoe_bus_message *m) { if (m) m->refs++; return m; }
void tomoe_message_unref(struct tomoe_bus_message *m) {
    if (!m || --m->refs) return;
    if (!m->data && !m->borrowed) {
        free((void *)m->path); free((void *)m->interface); free((void *)m->member);
        free((void *)m->destination); free((void *)m->error_name); free((void *)m->sender);
    }
    free(m->body.data); free(m);
}
const char *tomoe_message_sender(const struct tomoe_bus_message *m) { return m ? m->sender : NULL; }
const char *tomoe_message_path(const struct tomoe_bus_message *m) { return m ? m->path : NULL; }
const char *tomoe_message_interface(const struct tomoe_bus_message *m) { return m ? m->interface : NULL; }
const char *tomoe_message_member(const struct tomoe_bus_message *m) { return m ? m->member : NULL; }
const char *tomoe_message_error(const struct tomoe_bus_message *m) { return m ? m->error_name : NULL; }

static int message_parse(struct tomoe_bus *bus, const uint8_t *data, size_t size, struct tomoe_bus_message **out) {
    if (size < 16U || data[0] != 'l' || data[3] != 1 || data[1] < BUS_TYPE_CALL || data[1] > BUS_TYPE_SIGNAL) return -EBADMSG;
    uint32_t body_len, serial, fields_len;
    if (data_u32(data, 4, size, &body_len) < 0 || data_u32(data, 8, size, &serial) < 0 ||
        data_u32(data, 12, size, &fields_len) < 0 || fields_len > size - 16U) return -EBADMSG;
    size_t fields_end = 16U + fields_len, header_end = align_up(fields_end, 8U);
    if (header_end > size || body_len > size - header_end) return -EBADMSG;
    struct tomoe_bus_message *m = calloc(1, sizeof(*m) + size);
    if (!m) return -ENOMEM;
    m->refs = 1; m->bus = bus; m->type = data[1]; m->flags = data[2]; m->serial = serial;
    m->size = size; m->data = (uint8_t *)(m + 1);
    memcpy(m->data, data, size);
    int r = 0;
    for (size_t pos = 16U; (pos = align_up(pos, 8U)) < fields_end; ) {
        uint8_t code = m->data[pos++];
        const char *var; size_t after;
        if ((r = data_str(m->data, pos, fields_end, 1, &var, &after)) < 0) goto fail;
        size_t vat = align_up(after, sig_align(*var));
        if (code == BUS_FIELD_PATH || code == BUS_FIELD_INTERFACE || code == BUS_FIELD_MEMBER ||
            code == BUS_FIELD_ERROR || code == BUS_FIELD_DESTINATION || code == BUS_FIELD_SENDER) {
            const char *txt;
            if ((r = data_str(m->data, vat, fields_end, 0, &txt, &pos)) < 0) goto fail;
            const char **dst = code == BUS_FIELD_PATH ? &m->path : code == BUS_FIELD_INTERFACE ? &m->interface :
                               code == BUS_FIELD_MEMBER ? &m->member : code == BUS_FIELD_ERROR ? &m->error_name :
                               code == BUS_FIELD_DESTINATION ? &m->destination : &m->sender;
            *dst = txt; continue;
        }
        if (code == BUS_FIELD_REPLY && (r = data_u32(m->data, vat, fields_end, &m->reply_serial)) < 0) goto fail;
        if (code == BUS_FIELD_SIGNATURE) {
            const char *txt; size_t next;
            if ((r = data_str(m->data, vat, fields_end, 1, &txt, &next)) < 0) goto fail;
            size_t slen = strlen(txt);
            if (slen >= sizeof(m->signature_buffer)) { r = -EBADMSG; goto fail; }
            memcpy(m->signature_buffer, txt, slen + 1U);
        }
        if ((r = position_after(m->data, vat, var, fields_end, &pos)) < 0) goto fail;
    }
    m->signature = m->signature_buffer; m->body_start = m->cursor = header_end;
    m->body_end = header_end + body_len; m->depth = 1;
    m->frames[0] = (struct bus_frame){ .end = m->body_end, .signature = m->signature };
    *out = m;
    return 0;
fail:
    tomoe_message_unref(m);
    return r;
}
int tomoe_bus_process(struct tomoe_bus *bus) {
    if (!bus) return -EINVAL;
    if (bus->failed) return -bus->failed;
    if (bus->closed) return -ENOTCONN;
    int r = bus_try_flush(bus), processed = 0;
    if (r < 0 && r != -EAGAIN) { bus->failed = -r; return r; }
    for (;;) {
        if ((r = buffer_reserve(&bus->input, BUS_READ_CHUNK)) < 0) { bus->failed = -r; return r; }
        ssize_t n = recv(bus->fd, bus->input.data + bus->input.length, BUS_READ_CHUNK, MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            bus->failed = errno; return -errno;
        }
        if (!n) { bus->failed = ECONNRESET; return -ECONNRESET; }
        bus->input.length += (size_t)n;
    }
    for (;;) {
        size_t avail = bus->input.length - bus->input_start;
        if (avail < 16U) break;
        const uint8_t *d = bus->input.data + bus->input_start;
        uint32_t blen, flen;
        if (data_u32(d, 4, avail, &blen) < 0 || data_u32(d, 12, avail, &flen) < 0) { bus->failed = EPROTO; return -EPROTO; }
        size_t hend = align_up(16U + (size_t)flen, 8U);
        if (hend > BUS_MAX_MESSAGE || blen > BUS_MAX_MESSAGE - hend) { bus->failed = EMSGSIZE; return -EMSGSIZE; }
        size_t total = hend + blen;
        if (avail < total) break;
        struct tomoe_bus_message *m = NULL;
        if ((r = message_parse(bus, d, total, &m)) < 0) { bus->failed = -r; return r; }
        bus->input_start += total;
        dispatch_message(bus, m);
        tomoe_message_unref(m);
        processed++;
    }
    if (bus->input_start == bus->input.length) bus->input.length = bus->input_start = 0;
    else if (bus->input_start > 65536U) {
        memmove(bus->input.data, bus->input.data + bus->input_start, bus->input.length - bus->input_start);
        bus->input.length -= bus->input_start; bus->input_start = 0;
    }
    return processed;
}
int tomoe_bus_wait(struct tomoe_bus *bus, uint64_t usec) {
    if (!bus || bus->fd < 0) return -EINVAL;
    int timeout = -1;
    if (usec != UINT64_MAX) {
        uint64_t ms = usec / 1000U + (usec % 1000U ? 1U : 0U);
        timeout = ms > (uint64_t)INT_MAX ? INT_MAX : (int)ms;
    }
    struct pollfd p = { .fd = bus->fd, .events = (short)tomoe_bus_events(bus) };
    int r = poll(&p, 1, timeout);
    return r < 0 ? -errno : r;
}
int tomoe_bus_fd(const struct tomoe_bus *bus) { return bus && !bus->closed ? bus->fd : -1; }
int tomoe_bus_events(const struct tomoe_bus *bus) { return POLLIN | (bus && bus->output_start < bus->output.length ? POLLOUT : 0); }
int tomoe_bus_flush(struct tomoe_bus *bus) { if (!bus || bus->closed) return -ENOTCONN; int r = bus_try_flush(bus); return r == -EAGAIN ? 0 : r; }
int tomoe_bus_set_timeout(struct tomoe_bus *bus, uint64_t usec) { if (!bus) return -EINVAL; bus->timeout = usec; return 0; }
const char *tomoe_bus_unique_name(const struct tomoe_bus *bus) { return bus ? bus->unique : NULL; }

static const char *error_name_for(int err) {
    switch (-err) {
    case EINVAL: return "org.freedesktop.DBus.Error.InvalidArgs";
    case ENOMEM: return "org.freedesktop.DBus.Error.NoMemory";
    case EACCES: return "org.freedesktop.DBus.Error.AccessDenied";
    case ENOTSUP: return "org.freedesktop.DBus.Error.NotSupported";
    case ENOSPC: return "org.freedesktop.DBus.Error.LimitsExceeded";
    default: return "org.freedesktop.DBus.Error.Failed";
    }
}
static int xml_args(struct bus_buffer *xml, const char *sig, const char *dir) {
    for (const char *c = sig; *c; ) {
        const char *a = sig_after(c);
        if (!a) return -EINVAL;
        if (buffer_add(xml, "      <arg type=\"", 17) < 0 || buffer_add(xml, c, (size_t)(a - c)) < 0 ||
            (dir ? buffer_cat(xml, "\" direction=\"", dir, "\"/>\n", NULL) : buffer_add(xml, "\"/>\n", 4)) < 0) return -ENOMEM;
        c = a;
    }
    return 0;
}
static int object_introspect(struct tomoe_bus_slot *obj, struct tomoe_bus_message *m) {
    struct bus_buffer xml = {0};
    int r = buffer_cat(&xml,
        "<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\"\n"
        " \"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">\n<node>\n  <interface name=\"",
        obj->interface, "\">\n", NULL);
    for (size_t i = 0; r >= 0 && i < obj->method_count; i++) {
        const struct tomoe_bus_method *mt = &obj->methods[i];
        if ((r = buffer_cat(&xml, "    <method name=\"", mt->member, "\">\n", NULL)) >= 0) r = xml_args(&xml, mt->signature, "in");
        if (r >= 0) r = xml_args(&xml, mt->result, "out");
        if (r >= 0) r = buffer_cat(&xml, "    </method>\n", NULL);
    }
    for (size_t i = 0; r >= 0 && i < obj->property_count; i++) {
        const struct tomoe_bus_property *p = &obj->properties[i];
        r = buffer_cat(&xml, "    <property name=\"", p->name, "\" type=\"", p->signature, "\" access=\"read\"/>\n", NULL);
    }
    for (size_t i = 0; r >= 0 && i < obj->signal_count; i++) {
        const struct tomoe_bus_signal *sg = &obj->signals[i];
        if (!*sg->signature) r = buffer_cat(&xml, "    <signal name=\"", sg->name, "\"/>\n", NULL);
        else {
            if ((r = buffer_cat(&xml, "    <signal name=\"", sg->name, "\">\n", NULL)) >= 0) r = xml_args(&xml, sg->signature, NULL);
            if (r >= 0) r = buffer_cat(&xml, "    </signal>\n", NULL);
        }
    }
    if (r >= 0) r = buffer_cat(&xml,
        "  </interface>\n  <interface name=\"org.freedesktop.DBus.Peer\">\n    <method name=\"Ping\"/>\n"
        "    <method name=\"GetMachineId\">\n      <arg type=\"s\" name=\"machine_uuid\" direction=\"out\"/>\n"
        "    </method>\n  </interface>\n  <interface name=\"org.freedesktop.DBus.Properties\">\n"
        "    <method name=\"Get\">\n      <arg type=\"s\" direction=\"in\"/>\n      <arg type=\"s\" direction=\"in\"/>\n"
        "      <arg type=\"v\" direction=\"out\"/>\n    </method>\n    <method name=\"GetAll\">\n"
        "      <arg type=\"s\" direction=\"in\"/>\n      <arg type=\"a{sv}\" direction=\"out\"/>\n    </method>\n"
        "    <method name=\"Set\">\n      <arg type=\"s\" direction=\"in\"/>\n      <arg type=\"s\" direction=\"in\"/>\n"
        "      <arg type=\"v\" direction=\"in\"/>\n    </method>\n    <signal name=\"PropertiesChanged\">\n"
        "      <arg type=\"s\"/>\n      <arg type=\"a{sv}\"/>\n      <arg type=\"as\"/>\n    </signal>\n"
        "  </interface>\n  <interface name=\"org.freedesktop.DBus.Introspectable\">\n"
        "    <method name=\"Introspect\">\n      <arg type=\"s\" direction=\"out\"/>\n    </method>\n"
        "  </interface>\n</node>\n", NULL);
    if (r >= 0) r = buffer_byte(&xml, 0);
    if (r >= 0) { tomoe_message_read(m, ""); r = tomoe_reply_method_return(m, "s", (const char *)xml.data); }
    free(xml.data);
    return r;
}
static const struct tomoe_bus_property *object_property(struct tomoe_bus_slot *obj, const char *name) {
    for (size_t i = 0; i < obj->property_count; i++) if (!strcmp(obj->properties[i].name, name)) return &obj->properties[i];
    return NULL;
}
static int object_property_append(struct tomoe_bus_slot *obj, struct tomoe_bus_message *reply, const struct tomoe_bus_property *p) {
    if (p->get) return p->get(reply, p->name, obj->userdata);
    const void *v = (const char *)obj->userdata + p->offset;
    switch (*p->signature) {
    case 'u': return tomoe_message_append(reply, "u", *(const uint32_t *)v);
    case 'i': return tomoe_message_append(reply, "i", *(const int32_t *)v);
    case 'b': return tomoe_message_append(reply, "b", *(const int *)v);
    case 'y': return tomoe_message_append(reply, "y", *(const uint8_t *)v);
    case 't': return tomoe_message_append(reply, "t", *(const uint64_t *)v);
    case 'x': return tomoe_message_append(reply, "x", *(const int64_t *)v);
    case 'd': return tomoe_message_append(reply, "d", *(const double *)v);
    case 's': return tomoe_message_append(reply, "s", *(const char *const *)v);
    case 'o': return tomoe_message_append(reply, "o", *(const char *const *)v);
    default: return -EINVAL;
    }
}
static int emit_property_entry(struct tomoe_bus_slot *obj, struct tomoe_bus_message *m, const struct tomoe_bus_property *p) {
    int r = tomoe_message_open_container(m, TOMOE_BUS_DICT_ENTRY, "sv");
    if (r >= 0) r = tomoe_message_append(m, "s", p->name);
    if (r >= 0) r = tomoe_message_open_container(m, 'v', p->signature);
    if (r >= 0) r = object_property_append(obj, m, p);
    if (r >= 0) r = tomoe_message_close_container(m);
    return r >= 0 ? tomoe_message_close_container(m) : r;
}
static int object_properties(struct tomoe_bus_slot *obj, struct tomoe_bus_message *m) {
    if (!m->member) return -EINVAL;
    if (!strcmp(m->member, "Set"))
        return tomoe_reply_method_error(m, "org.freedesktop.DBus.Error.PropertyReadOnly", "properties are read-only");
    int is_get = !strcmp(m->member, "Get"), is_all = !strcmp(m->member, "GetAll");
    if (!is_get && !is_all) return 0;
    const char *iface = NULL, *name = NULL;
    if ((is_get ? tomoe_message_read(m, "ss", &iface, &name) : tomoe_message_read(m, "s", &iface)) <= 0)
        return tomoe_reply_method_error(m, "org.freedesktop.DBus.Error.InvalidArgs", "invalid arguments");
    if (strcmp(iface, obj->interface))
        return tomoe_reply_method_error(m, "org.freedesktop.DBus.Error.UnknownInterface", "no such interface %s", iface);
    const struct tomoe_bus_property *prop = is_get ? object_property(obj, name) : NULL;
    if (is_get && !prop)
        return tomoe_reply_method_error(m, "org.freedesktop.DBus.Error.UnknownProperty", "no such property %s", name);
    struct tomoe_bus_message reply;
    message_init_out(&reply, m->bus, BUS_TYPE_RETURN, m->sender, NULL, NULL, NULL);
    reply.discard = m->flags & 1; reply.reply_serial = m->serial;
    int r;
    if (is_get) {
        r = tomoe_message_open_container(&reply, 'v', prop->signature);
        if (r >= 0) r = object_property_append(obj, &reply, prop);
        if (r >= 0) r = tomoe_message_close_container(&reply);
    } else {
        r = tomoe_message_open_container(&reply, 'a', "{sv}");
        for (size_t i = 0; r >= 0 && i < obj->property_count; i++) r = emit_property_entry(obj, &reply, &obj->properties[i]);
        if (r >= 0) r = tomoe_message_close_container(&reply);
    }
    if (r >= 0) r = message_seal(reply.bus, &reply);
    free(reply.body.data);
    return r < 0 ? r : 1;
}
static int object_dispatch(struct tomoe_bus_slot *obj, struct tomoe_bus_message *m) {
    int r = 0;
    if (m->interface && !strcmp(m->interface, "org.freedesktop.DBus.Peer")) {
        if (m->member && !strcmp(m->member, "Ping")) r = tomoe_reply_method_return(m, "");
        else if (m->member && !strcmp(m->member, "GetMachineId")) {
            char id[64] = {0};
            int fd = open("/etc/machine-id", O_RDONLY | O_CLOEXEC);
            if (fd < 0) fd = open("/var/lib/dbus/machine-id", O_RDONLY | O_CLOEXEC);
            if (fd < 0) r = -ENOENT;
            else {
                ssize_t n = read(fd, id, sizeof(id) - 1U); close(fd);
                if (n <= 0) r = -EIO;
                else { id[strcspn(id, "\r\n")] = '\0'; r = tomoe_reply_method_return(m, "s", id); }
            }
        }
    } else if (m->interface && !strcmp(m->interface, "org.freedesktop.DBus.Properties")) r = object_properties(obj, m);
    else if (m->interface && !strcmp(m->interface, "org.freedesktop.DBus.Introspectable")) r = object_introspect(obj, m);
    else if (!m->interface || !strcmp(m->interface, obj->interface)) {
        for (size_t i = 0; i < obj->method_count; i++) {
            const struct tomoe_bus_method *mt = &obj->methods[i];
            if (strcmp(mt->member, m->member)) continue;
            if (m->signature && strcmp(m->signature, mt->signature))
                r = tomoe_reply_method_error(m, "org.freedesktop.DBus.Error.InvalidArgs",
                    "signature %s does not match %s", m->signature, mt->signature);
            else {
                obj->running = 1; r = mt->call(m, obj->userdata); obj->running = 0;
                r = r < 0 ? tomoe_reply_method_error(m, error_name_for(r), "%s", strerror(-r)) : 1;
            }
            break;
        }
    }
    return r ? r : tomoe_reply_method_error(m, "org.freedesktop.DBus.Error.UnknownMethod",
        "no method %s", m->member ? m->member : "");
}
static int ns_match(const char *prefix, const char *value, char sep) {
    size_t len = strlen(prefix);
    return !strncmp(prefix, value, len) && (!value[len] || value[len] == sep);
}
static int rule_matches(const struct bus_rule *r, struct tomoe_bus_message *m) {
    if ((r->has_type && m->type != BUS_TYPE_SIGNAL) ||
        (r->sender && (!m->sender || (r->sender[0] == ':' && strcmp(r->sender, m->sender)))) ||
        (r->path && (!m->path || strcmp(r->path, m->path))) ||
        (r->path_ns && (!m->path || !ns_match(r->path_ns, m->path, '/'))) ||
        (r->interface && (!m->interface || strcmp(r->interface, m->interface))) ||
        (r->member && (!m->member || strcmp(r->member, m->member)))) return 0;
    if (r->arg0 || r->arg0_ns) {
        struct tomoe_bus_message copy = *m; const char *arg = NULL;
        if (tomoe_message_read(&copy, "s", &arg) <= 0 || !arg) return 0;
        if ((r->arg0 && strcmp(r->arg0, arg)) || (r->arg0_ns && !ns_match(r->arg0_ns, arg, '.'))) return 0;
    }
    return 1;
}
static int dispatch_message(struct tomoe_bus *bus, struct tomoe_bus_message *m) {
    if (m->type == BUS_TYPE_SIGNAL) {
        for (struct tomoe_bus_slot *s = bus->slots, *next; s; s = next) {
            next = s->next;
            if (s->kind == BUS_SLOT_MATCH && rule_matches(s->rule, m)) {
                s->running = 1; if (s->handle) s->handle(m, s->userdata); s->running = 0;
                if (!s->refs) slot_free(s);
            }
        }
        return 0;
    }
    if (m->type == BUS_TYPE_RETURN || m->type == BUS_TYPE_ERROR) {
        struct tomoe_bus_slot *s = bus->slots;
        while (s && (s->kind != BUS_SLOT_CALL || s->done || s->serial != m->reply_serial)) s = s->next;
        if (!s) return 0;
        slot_unlink(s);
        if (s->handle) {
            s->done = s->running = 1; s->handle(m, s->userdata); s->running = 0;
            if (!s->refs || s->anonymous) { s->refs = 0; slot_free(s); }
        } else if (!s->collect) { s->refs = 0; slot_free(s); }
        else { s->result = m->type == BUS_TYPE_ERROR ? -EIO : 0; s->collected = tomoe_message_ref(m); s->done = 1; }
        return 0;
    }
    if (m->type != BUS_TYPE_CALL) return 0;
    if (!m->path || !m->member)
        return tomoe_reply_method_error(m, "org.freedesktop.DBus.Error.InvalidArgs", "incomplete call"), 0;
    for (struct tomoe_bus_slot *s = bus->slots; s; s = s->next)
        if (s->kind == BUS_SLOT_OBJECT && !strcmp(s->path, m->path)) { object_dispatch(s, m); return 0; }
    tomoe_reply_method_error(m, "org.freedesktop.DBus.Error.UnknownObject", "no object %s", m->path);
    return 0;
}
static int rule_parse(struct bus_rule *r, const char *text) {
    static const struct { const char *name; size_t off, max; } fields[] = {
        { "sender", offsetof(struct bus_rule, sender), BUS_MAX_NAME }, { "path", offsetof(struct bus_rule, path), BUS_MAX_PATH },
        { "path_namespace", offsetof(struct bus_rule, path_ns), BUS_MAX_PATH }, { "interface", offsetof(struct bus_rule, interface), BUS_MAX_NAME },
        { "member", offsetof(struct bus_rule, member), BUS_MAX_NAME }, { "arg0", offsetof(struct bus_rule, arg0), BUS_MAX_NAME },
        { "arg0namespace", offsetof(struct bus_rule, arg0_ns), BUS_MAX_NAME },
    };
    for (const char *c = text; *c; ) {
        const char *eq = strchr(c, '=');
        if (!eq || eq[1] != '\'') return -EINVAL;
        size_t klen = (size_t)(eq - c);
        const char *val = eq + 2, *end = strchr(val, '\'');
        if (!end) return -EINVAL;
        size_t vlen = (size_t)(end - val);
        if (klen >= BUS_MAX_RULE || vlen >= BUS_MAX_RULE) return -EINVAL;
        if (klen == 4 && !strncmp(c, "type", 4)) {
            if (vlen != 6 || strncmp(val, "signal", 6)) return -EINVAL;
            r->has_type = 1;
        } else {
            size_t i = 0;
            for (; i < sizeof(fields) / sizeof(fields[0]); i++)
                if (strlen(fields[i].name) == klen && !strncmp(c, fields[i].name, klen)) break;
            if (i == sizeof(fields) / sizeof(fields[0]) || vlen + 1U > fields[i].max) return -EINVAL;
            char **dst = (char **)((char *)r + fields[i].off);
            free(*dst);
            if (!(*dst = text_copy_n(val, vlen))) return -ENOMEM;
        }
        c = end + 1;
        if (*c == ',') c++; else if (*c) return -EINVAL;
    }
    return 0;
}
static int bus_exchange(struct tomoe_bus *bus, struct tomoe_bus_message *m, uint64_t wait_usec, struct tomoe_bus_message **reply) {
    struct tomoe_bus_slot *slot = slot_new(BUS_SLOT_CALL);
    if (!slot) return -ENOMEM;
    int r = message_seal(bus, m);
    if (r < 0) { free(slot); return r; }
    slot->serial = m->serial; slot->anonymous = slot->collect = 1;
    slot_link(bus, slot);
    uint64_t deadline = deadline_after(monotonic_usec(), wait_usec);
    while (!slot->done) {
        r = tomoe_bus_process(bus);
        if (r < 0 && r != -EAGAIN && r != -EINTR) { slot_drop(slot); return r; }
        if (slot->done) break;
        uint64_t now = monotonic_usec();
        if (now >= deadline) { slot_drop(slot); return -ETIMEDOUT; }
        r = tomoe_bus_wait(bus, deadline - now);
        if (r < 0 && r != -EINTR) { slot_drop(slot); return r; }
    }
    r = slot->result;
    struct tomoe_bus_message *col = slot->collected;
    slot->collected = NULL; slot_drop(slot);
    if (r < 0) { tomoe_message_unref(col); return r; }
    if (reply) *reply = col; else tomoe_message_unref(col);
    return 0;
}
int tomoe_bus_call(struct tomoe_bus *bus, const char *dest, const char *path, const char *iface,
                   const char *member, const char *sig, ...) {
    if (!bus || bus->closed) return -ENOTCONN;
    struct tomoe_bus_message m;
    message_init_out(&m, bus, BUS_TYPE_CALL, dest, path, iface, member);
    va_list ap; va_start(ap, sig); int r = message_append_va(&m, sig, &ap); va_end(ap);
    if (r >= 0) r = bus_exchange(bus, &m, bus->timeout ? bus->timeout : 25000000ULL, NULL);
    free(m.body.data);
    return r;
}
static int bus_call_async_va(struct tomoe_bus *bus, struct tomoe_bus_slot **slot_out, const char *dest,
        const char *path, const char *iface, const char *member,
        int (*reply)(struct tomoe_bus_message *, void *), void *userdata, const char *sig, va_list *ap) {
    if (!bus || bus->closed) return -ENOTCONN;
    struct tomoe_bus_message m;
    message_init_out(&m, bus, BUS_TYPE_CALL, dest, path, iface, member);
    int r = message_append_va(&m, sig, ap);
    struct tomoe_bus_slot *slot = r >= 0 ? slot_new(BUS_SLOT_CALL) : NULL;
    if (r >= 0 && !slot) r = -ENOMEM;
    if (r >= 0) r = message_seal(bus, &m);
    free(m.body.data);
    if (r < 0) { free(slot); return r; }
    slot->serial = m.serial; slot->handle = reply; slot->userdata = userdata; slot->anonymous = !slot_out;
    slot_link(bus, slot);
    if (slot_out) { *slot_out = slot; return 1; }
    return 0;
}
int tomoe_bus_call_async(struct tomoe_bus *bus, struct tomoe_bus_slot **slot, const char *dest, const char *path,
        const char *iface, const char *member, int (*reply)(struct tomoe_bus_message *, void *), void *ud, const char *sig, ...) {
    va_list ap; va_start(ap, sig);
    int r = bus_call_async_va(bus, slot, dest, path, iface, member, reply, ud, sig, &ap);
    va_end(ap); return r;
}
int tomoe_bus_call_asyncv(struct tomoe_bus *bus, struct tomoe_bus_slot **slot, const char *dest, const char *path,
        const char *iface, const char *member, int (*reply)(struct tomoe_bus_message *, void *), void *ud, const char *sig, va_list ap) {
    va_list copy; va_copy(copy, ap);
    int r = bus_call_async_va(bus, slot, dest, path, iface, member, reply, ud, sig, &copy);
    va_end(copy); return r;
}
int tomoe_bus_add_match(struct tomoe_bus *bus, struct tomoe_bus_slot **slot_out, const char *rule,
        int (*handle)(struct tomoe_bus_message *, void *), void *userdata) {
    if (!bus || !rule) return -EINVAL;
    struct tomoe_bus_slot *slot = slot_new(BUS_SLOT_MATCH);
    if (!slot || !(slot->rule = calloc(1, sizeof(*slot->rule)))) { free(slot); return -ENOMEM; }
    int r = rule_parse(slot->rule, rule);
    if (r < 0) { slot_free(slot); return r; }
    slot->handle = handle; slot->userdata = userdata;
    slot_link(bus, slot);
    r = tomoe_bus_call(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "AddMatch", "s", rule);
    if (r < 0) { slot_drop(slot); return r; }
    if (slot_out) *slot_out = slot;
    return 0;
}
int tomoe_bus_add_object(struct tomoe_bus *bus, struct tomoe_bus_slot **slot_out, const char *path, const char *iface,
        const struct tomoe_bus_method *methods, size_t method_count, const struct tomoe_bus_property *properties,
        size_t property_count, const struct tomoe_bus_signal *signals, size_t signal_count, void *userdata) {
    if (!bus || !path || !iface) return -EINVAL;
    struct tomoe_bus_slot *s = slot_new(BUS_SLOT_OBJECT);
    if (!s) return -ENOMEM;
    if (!(s->path = text_copy(path)) || !(s->interface = text_copy(iface))) { slot_free(s); return -ENOMEM; }
    s->methods = methods; s->method_count = method_count; s->properties = properties; s->property_count = property_count;
    s->signals = signals; s->signal_count = signal_count; s->userdata = userdata;
    slot_link(bus, s);
    if (slot_out) *slot_out = s;
    return 0;
}
int tomoe_bus_request_name(struct tomoe_bus *bus, const char *name) {
    if (!bus || !name || !tomoe_bus_name_is_valid(name)) return -EINVAL;
    struct tomoe_bus_message m, *reply = NULL;
    message_init_out(&m, bus, BUS_TYPE_CALL, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName");
    int r = tomoe_message_append(&m, "su", name, (uint32_t)0);
    if (r >= 0) r = bus_exchange(bus, &m, bus->timeout ? bus->timeout : 25000000ULL, &reply);
    free(m.body.data);
    if (r < 0) return r;
    uint32_t outcome = 0;
    r = tomoe_message_read(reply, "u", &outcome);
    tomoe_message_unref(reply);
    return r <= 0 ? -EPROTO : (outcome == 1U || outcome == 4U ? 1 : 0);
}
int tomoe_bus_emit_signal(struct tomoe_bus *bus, const char *path, const char *iface, const char *member, const char *sig, ...) {
    if (!bus || bus->closed) return -ENOTCONN;
    if (!path || !iface || !member) return -ENOMEM;
    struct tomoe_bus_message m;
    message_init_out(&m, bus, BUS_TYPE_SIGNAL, NULL, path, iface, member);
    va_list ap; va_start(ap, sig); int r = message_append_va(&m, sig, &ap); va_end(ap);
    if (r >= 0) r = message_seal(bus, &m);
    free(m.body.data);
    return r;
}
int tomoe_bus_emit_properties_changed(struct tomoe_bus *bus, const char *path, const char *iface, ...) {
    if (!bus || bus->closed) return -ENOTCONN;
    struct tomoe_bus_slot *obj = NULL;
    for (struct tomoe_bus_slot *s = bus->slots; s; s = s->next)
        if (s->kind == BUS_SLOT_OBJECT && !strcmp(s->path, path) && !strcmp(s->interface, iface)) obj = s;
    if (!obj) return -EINVAL;
    struct tomoe_bus_message m;
    message_init_out(&m, bus, BUS_TYPE_SIGNAL, NULL, path, "org.freedesktop.DBus.Properties", "PropertiesChanged");
    int r = tomoe_message_append(&m, "s", iface);
    if (r >= 0) r = tomoe_message_open_container(&m, 'a', "{sv}");
    if (r >= 0) {
        va_list ap; va_start(ap, iface);
        const char *name = va_arg(ap, const char *);
        if (!name) {
            for (size_t i = 0; i < obj->property_count && r >= 0; i++)
                if (obj->properties[i].changing) r = emit_property_entry(obj, &m, &obj->properties[i]);
        } else {
            for (; name && r >= 0; name = va_arg(ap, const char *)) {
                const struct tomoe_bus_property *p = object_property(obj, name);
                if (p && p->changing) r = emit_property_entry(obj, &m, p);
            }
        }
        va_end(ap);
    }
    if (r >= 0) r = tomoe_message_close_container(&m);
    if (r >= 0) r = tomoe_message_open_container(&m, 'a', "s");
    if (r >= 0) r = tomoe_message_close_container(&m);
    if (r >= 0) r = message_seal(bus, &m);
    free(m.body.data);
    return r;
}
int tomoe_bus_send(struct tomoe_bus *bus, struct tomoe_bus_message *m) {
    if (!m) return -EINVAL;
    struct tomoe_bus *target = bus ? bus : m->bus;
    return (!target || target->closed) ? -ENOTCONN : message_seal(target, m);
}
int tomoe_message_new_method_return(struct tomoe_bus_message *call, struct tomoe_bus_message **reply) {
    if (!call || !reply || call->type != BUS_TYPE_CALL) return -EINVAL;
    struct tomoe_bus_message *m = calloc(1, sizeof(*m));
    if (!m) return -ENOMEM;
    m->refs = 1; m->depth = 1; m->bus = call->bus; m->type = BUS_TYPE_RETURN;
    m->signature = m->out_signature; m->frames[0].signature = m->signature_buffer;
    m->discard = call->flags & 1; m->reply_serial = call->serial;
    m->destination = text_copy(call->sender);
    if (call->sender && !m->destination) { tomoe_message_unref(m); return -ENOMEM; }
    *reply = m;
    return 0;
}
int tomoe_reply_method_errorv(struct tomoe_bus_message *call, const char *name, const char *fmt, va_list ap) {
    if (!call || !name) return -EINVAL;
    struct tomoe_bus_message m;
    message_init_out(&m, call->bus, BUS_TYPE_ERROR, call->sender, NULL, NULL, NULL);
    m.discard = call->flags & 1; m.reply_serial = call->serial; m.error_name = name;
    char text[512] = "";
    if (fmt && vsnprintf(text, sizeof(text), fmt, ap) < 0) text[0] = '\0';
    int r = tomoe_message_append(&m, "s", text);
    if (r >= 0) r = message_seal(call->bus, &m);
    free(m.body.data);
    return r < 0 ? r : 1;
}
int tomoe_reply_method_error(struct tomoe_bus_message *call, const char *name, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); int r = tomoe_reply_method_errorv(call, name, fmt, ap); va_end(ap); return r;
}
int tomoe_reply_method_return(struct tomoe_bus_message *call, const char *sig, ...) {
    if (!call || call->type != BUS_TYPE_CALL) return -EINVAL;
    struct tomoe_bus_message m;
    message_init_out(&m, call->bus, BUS_TYPE_RETURN, call->sender, NULL, NULL, NULL);
    m.discard = call->flags & 1; m.reply_serial = call->serial;
    va_list ap; va_start(ap, sig); int r = message_append_va(&m, sig, &ap); va_end(ap);
    if (r >= 0) r = message_seal(m.bus, &m);
    free(m.body.data);
    return r < 0 ? r : 1;
}
int tomoe_message_read(struct tomoe_bus_message *m, const char *sig, ...) {
    va_list ap; va_start(ap, sig); int r = 1;
    for (const char *c = sig; *c && r > 0; c++) {
        if (!basic_type(*c)) { r = -EINVAL; break; }
        if ((r = message_read_basic(m, *c, &ap)) > 0) { int adv = parent_advance(m); if (adv < 0) r = adv; }
    }
    va_end(ap);
    return r;
}
int tomoe_message_read_array(struct tomoe_bus_message *m, char type, const void **data, size_t *length) {
    if (!m || !data || !length) return -EINVAL;
    size_t lim = message_limit(m), pos = align_up(m->cursor, 4U), a = sig_align(type);
    if (pos >= lim) return 0;
    uint32_t bytes;
    if (!a) return -EINVAL;
    if (data_u32(m->data, pos, lim, &bytes) < 0) return -EBADMSG;
    size_t start = align_up(pos + 4U, a);
    if (start > lim || bytes > lim - start) return -EBADMSG;
    *data = m->data + start; *length = bytes; m->cursor = start + bytes;
    int r = parent_advance(m);
    return r < 0 ? r : 1;
}
int tomoe_message_enter_container(struct tomoe_bus_message *m, char type, const char *contents) {
    if (!m) return -EINVAL;
    size_t lim = message_limit(m), pos = m->cursor, start = pos, end = pos;
    if (pos >= lim) return 0;
    const char *inner = contents; int r;
    if (type == 'a') {
        size_t a = contents ? sig_align(*contents) : 0;
        if (!a) return -EINVAL;
        pos = align_up(pos, 4U);
        uint32_t len;
        if ((r = data_u32(m->data, pos, lim, &len)) < 0) return r;
        start = align_up(pos + 4U, a);
        if (start > lim || len > lim - start) return -EBADMSG;
        end = start + len;
    } else if (type == TOMOE_BUS_STRUCT || type == TOMOE_BUS_DICT_ENTRY) {
        if (!contents) return -EINVAL;
        start = align_up(pos, 8U);
        if ((r = position_after(m->data, start, contents, lim, &end)) < 0) return r;
    } else if (type == 'v') {
        const char *wire;
        if ((r = data_str(m->data, pos, lim, 1, &wire, &start)) < 0) return r;
        if (contents && strcmp(contents, wire)) return -EBADMSG;
        if ((r = position_after(m->data, start, wire, lim, &end)) < 0) return r;
        inner = wire;
    } else return -EINVAL;
    if ((r = parent_advance(m)) < 0) return r;
    if (m->depth >= BUS_MAX_DEPTH) return -ENOBUFS;
    m->frames[m->depth++] = (struct bus_frame){ .end = end, .signature = inner, .repeat = type == 'a' };
    m->cursor = start;
    return 1;
}
int tomoe_message_exit_container(struct tomoe_bus_message *m) {
    if (!m || m->depth <= 1) return -EINVAL;
    struct bus_frame *f = &m->frames[m->depth - 1];
    if (m->cursor > f->end) return -EBADMSG;
    m->cursor = f->end; m->depth--;
    return 1;
}
int tomoe_message_peek_type(struct tomoe_bus_message *m, char *type, const char **contents) {
    if (!m || !type) return -EINVAL;
    struct bus_frame *f = &m->frames[m->depth - 1];
    if (m->cursor >= f->end) return 0;
    if (!f->signature || !f->signature[f->position]) return -EBADMSG;
    const char *c = f->signature + f->position, *inner = NULL;
    char v = *c;
    if (v == '{' || v == '(' || v == 'a') {
        const char *end = sig_after(c);
        if (!end) return -EBADMSG;
        size_t len = (size_t)(end - (c + 1)) - (v == 'a' ? 0U : 1U);
        if (len >= sizeof(m->contents)) return -EBADMSG;
        memcpy(m->contents, c + 1, len); m->contents[len] = '\0';
        inner = m->contents;
        if (v != 'a') v = v == '{' ? TOMOE_BUS_DICT_ENTRY : TOMOE_BUS_STRUCT;
    } else if (v == 'v') {
        const char *txt; size_t next;
        int r = data_str(m->data, m->cursor, f->end, 1, &txt, &next);
        if (r < 0) return r;
        size_t len = strlen(txt);
        if (len >= sizeof(m->contents)) return -EBADMSG;
        memcpy(m->contents, txt, len + 1U); inner = m->contents;
    }
    *type = v; if (contents) *contents = inner;
    return 1;
}
int tomoe_message_skip(struct tomoe_bus_message *m, const char *contents) {
    if (!m) return -EINVAL;
    struct bus_frame *f = &m->frames[m->depth - 1];
    if (!contents) { m->cursor = f->end; return 1; }
    size_t next; int r = position_after(m->data, m->cursor, contents, f->end, &next);
    if (r < 0) return r;
    m->cursor = next;
    for (const char *c = contents; *c; ) { if (!(c = sig_after(c))) return -EBADMSG; if ((r = parent_advance(m)) < 0) return r; }
    return 1;
}
int tomoe_message_at_end(struct tomoe_bus_message *m, int complete) {
    if (!m) return -EINVAL;
    return complete ? (m->depth == 1 && m->cursor >= m->body_end) : (m->cursor >= message_limit(m));
}
int tomoe_message_append(struct tomoe_bus_message *m, const char *sig, ...) {
    va_list ap; va_start(ap, sig); int r = message_append_va(m, sig, &ap); va_end(ap); return r;
}
static int is_ident_char(unsigned char ch, int allow_dash) {
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
           (ch >= '0' && ch <= '9') || ch == '_' || (allow_dash && ch == '-');
}
int tomoe_bus_name_is_valid(const char *name) {
    if (!name || !*name || strlen(name) > 255U) return 0;
    int unique = name[0] == ':', empty = 1, first = 1;
    const char *c = name + unique;
    if (!*c || (!unique && !strchr(name, '.'))) return 0;
    for (; *c; c++) {
        unsigned char ch = (unsigned char)*c;
        if (ch == '.') { if (empty) return 0; empty = 1; first = 0; continue; }
        if (!is_ident_char(ch, 1) || (!unique && first && ch >= '0' && ch <= '9')) return 0;
        empty = 0;
    }
    return !empty;
}
int tomoe_bus_path_is_valid(const char *path) {
    if (!path || path[0] != '/') return 0;
    if (!path[1]) return 1;
    int empty = 1;
    for (const char *c = path + 1; *c; c++) {
        if (*c == '/') { if (empty) return 0; empty = 1; }
        else if (!is_ident_char((unsigned char)*c, 0)) return 0;
        else empty = 0;
    }
    return !empty;
}
int tomoe_bus_open_address(struct tomoe_bus **out, const char *address, uint64_t timeout_usec) {
    if (!out || !address) return -EINVAL;
    int err = 0, fd = bus_connect_socket(address, &err);
    if (fd < 0) return -err;
    struct tomoe_bus *bus = calloc(1, sizeof(*bus));
    if (!bus) { close(fd); return -ENOMEM; }
    bus->refs = 1; bus->fd = fd; bus->timeout = timeout_usec;
    int r = bus_authenticate(fd), fl = r >= 0 ? fcntl(fd, F_GETFL, 0) : -1;
    if (r >= 0 && (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0)) r = -errno;
    struct tomoe_bus_message m, *reply = NULL;
    if (r >= 0) {
        message_init_out(&m, bus, BUS_TYPE_CALL, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "Hello");
        r = bus_exchange(bus, &m, timeout_usec, &reply);
        free(m.body.data);
    }
    if (r >= 0) {
        const char *unique = NULL;
        r = tomoe_message_read(reply, "s", &unique);
        if (r > 0 && unique) snprintf(bus->unique, sizeof(bus->unique), "%s", unique);
        tomoe_message_unref(reply);
        if (r <= 0) r = -EPROTO;
    }
    if (r < 0) { tomoe_bus_unref(bus); return r; }
    *out = bus;
    return 0;
}
int tomoe_bus_open_session(struct tomoe_bus **out, uint64_t timeout_usec) {
    if (!out) return -EINVAL;
    const char *addr = getenv("DBUS_SESSION_BUS_ADDRESS");
    char buf[BUS_MAX_PATH + 32U];
    if (!addr || !*addr) {
        const char *rt = getenv("XDG_RUNTIME_DIR");
        if (!rt || !*rt) return -ENOMEDIUM;
        int n = snprintf(buf, sizeof(buf), "unix:path=%s/bus", rt);
        if (n <= 0 || (size_t)n >= sizeof(buf)) return -ENAMETOOLONG;
        addr = buf;
    }
    return tomoe_bus_open_address(out, addr, timeout_usec);
}
int tomoe_bus_open_system(struct tomoe_bus **out, uint64_t timeout_usec) {
    if (!out) return -EINVAL;
    const char *addr = getenv("DBUS_SYSTEM_BUS_ADDRESS");
    return tomoe_bus_open_address(out, (addr && *addr) ? addr : "unix:path=/run/dbus/system_bus_socket", timeout_usec);
}
void tomoe_bus_close(struct tomoe_bus *bus) {
    if (!bus || bus->closed) return;
    bus->closed = 1;
    if (bus->fd >= 0) { close(bus->fd); bus->fd = -1; }
}
struct tomoe_bus *tomoe_bus_unref(struct tomoe_bus *bus) {
    if (!bus || --bus->refs) return bus;
    tomoe_bus_close(bus);
    for (struct tomoe_bus_slot *s = bus->slots, *next; s; s = next) { next = s->next; s->bus = NULL; s->refs = 0; slot_free(s); }
    free(bus->input.data); free(bus->output.data); free(bus);
    return NULL;
}
void tomoe_bus_flush_close_unref(struct tomoe_bus *bus) {
    if (!bus) return;
    tomoe_bus_flush(bus); tomoe_bus_close(bus); tomoe_bus_unref(bus);
}
