#define _GNU_SOURCE

#include "pipewire.h"

#define PWN_MAX_BUFFERS 32
#define PWN_MAX_TARGETS 16
#define PWN_MAX_PARAM 1024
#define PWN_RING 8192u

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

struct pwn_target { uint32_t id; int fd, active; void *activation; size_t size; };
struct pwn_slot { float *frames; struct pwn_chunk *chunk; uint32_t maxsize; };
struct pwn_param { uint32_t id, flags; uint8_t pod[PWN_MAX_PARAM]; size_t len; int dirty; };

struct pwn_port {
    struct { uint32_t status, buffer_id; } *io;
    struct { uint32_t delay, size; double rate; uint32_t flags; int32_t delay_frac; } *ratematch;
    struct pwn_slot slots[PWN_MAX_BUFFERS];
    uint32_t n_slots, free_list[PWN_MAX_BUFFERS], n_free;
    struct pwn_param params[9];
    size_t n_params;
};

struct pwn_client {
    struct pwn_ops ops;
    void *data;
    pthread_t thread;
    int wake;
    volatile int quit;
    const char *app_name, *node_name;
    uint32_t rate, channels, node_proxy, node_global;
    struct pww wire;
    int bound, active_sent, paused, streaming, faulted, process_fd, complete_fd;
    void *activation, *position, *clock;
    size_t activation_size, n_targets, n_node_params;
    struct pwn_port ports[2];
    struct pwn_target targets[PWN_MAX_TARGETS];
    struct pwn_param node_params[5];
    float volume, channel_volumes[2], soft_volumes[2], gain[2], *src[2];
    uint32_t n_channel_volumes, n_soft_volumes, src_have;
    int mute, soft_mute, have_soft_volume, src_active;
    uint64_t src_base;
    double src_pos, src_ratio;
    struct pwn_chunk src_chunk[2];
};

static void report(struct pwn_client *c, int st, int err) { if (c->ops.state) c->ops.state(c->data, st, err); }
static int fault(struct pwn_client *c, int err) { report(c, PWN_RETRYING, err); c->faulted = 1; return -1; }
static uint64_t now_ns(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static int eventfd_write1(int fd) { uint64_t one = 1; return (int)write(fd, &one, sizeof(one)); }
static int eventfd_read1(int fd) { uint64_t n; return (int)read(fd, &n, sizeof(n)); }

static int take_fd(struct pwn_client *c, int64_t idx) {
    if (idx < 0 || idx >= (int64_t)c->wire.n_fds || c->wire.fds[idx] < 0) return -1;
    int fd = c->wire.fds[idx]; c->wire.fds[idx] = -1;
    return fd;
}
static void msg_begin(struct pww_build *b, struct pww_frame *root, uint8_t *storage, uint32_t cap) {
    pww_build_init(b, storage, cap); pww_pod_struct_begin(b, root);
}
static void port_clear(struct pwn_client *c, unsigned pid) {
    pww_unmap_owner(&c->wire, (int)pid);
    c->ports[pid].n_slots = c->ports[pid].n_free = 0;
}
static struct pwn_param *find_param(struct pwn_param *ps, size_t n, uint32_t id) {
    for (size_t i = 0; i < n; i++) if (ps[i].id == id) return &ps[i];
    return NULL;
}
static void add_param(struct pwn_param *ps, size_t *n, size_t max, uint32_t id, uint32_t fl, const void *pod, size_t len) {
    if (len > PWN_MAX_PARAM) return;
    struct pwn_param *p = find_param(ps, *n, id);
    if (!p) { if (*n >= max) return; p = &ps[(*n)++]; memset(p, 0, sizeof(*p)); p->id = id; }
    memcpy(p->pod, pod, len); p->len = len; p->flags |= fl; p->dirty = 1;
}
static void emit_params(struct pww_build *b, struct pwn_param *ps, size_t count) {
    uint32_t n = 0;
    for (size_t i = 0; i < count; i++) {
        if (ps[i].dirty) { ps[i].flags ^= SPA_PARAM_INFO_SERIAL; ps[i].dirty = 0; }
        if (ps[i].len) n++;
    }
    pww_pod_int(b, (int32_t)n);
    for (size_t i = 0; i < count; i++) if (ps[i].len) pww_build_raw_pod(b, ps[i].pod, ps[i].len);
}
static void emit_param_infos(struct pww_build *b, struct pwn_param *ps, size_t count, const uint32_t (*specs)[2], size_t ns) {
    pww_pod_int(b, (int32_t)ns);
    for (size_t i = 0; i < ns; i++) {
        struct pwn_param *p = specs[i][1] == UINT32_MAX ? NULL : find_param(ps, count, specs[i][0]);
        pww_pod_id(b, specs[i][0]);
        pww_pod_int(b, (int32_t)(specs[i][1] == UINT32_MAX ? 0 : (p ? specs[i][1] | p->flags : specs[i][1])));
    }
}
static float clamp_vol(float v) { return !(v > 0.0f) ? 0.0f : v > 10.0f ? 10.0f : v; }
static void update_gains(struct pwn_client *c) {
    int muted = c->have_soft_volume ? c->soft_mute : c->mute;
    const float *vols = c->have_soft_volume ? c->soft_volumes : c->channel_volumes;
    uint32_t n = c->have_soft_volume ? c->n_soft_volumes : c->n_channel_volumes;
    float vol = muted ? 0.0f : clamp_vol(c->volume);
    for (unsigned i = 0; i < 2; i++) c->gain[i] = n >= 2 ? clamp_vol(vols[i]) * vol : vol;
}
static void apply_gain(float *frames, uint32_t count, float gain) {
    if (gain == 0.0f) memset(frames, 0, count * sizeof(float));
    else if (gain != 1.0f) for (uint32_t i = 0; i < count; i++) frames[i] *= gain;
}
static size_t build_props(struct pwn_client *c, uint8_t *storage, uint32_t cap) {
    struct pww_build b; struct pww_frame f;
    pww_build_init(&b, storage, cap);
    pww_pod_object_begin(&b, &f, SPA_TYPE_OBJECT_PROPS, SPA_PARAM_PROPS);
    pww_pod_prop_float(&b, SPA_PROP_VOLUME, c->volume);
    pww_pod_prop_bool(&b, SPA_PROP_MUTE, c->mute);
    pww_pod_prop_array_floats(&b, SPA_PROP_CHANNELVOLUMES, c->channel_volumes, 2);
    pww_pod_prop_bool(&b, SPA_PROP_SOFTMUTE, c->soft_mute);
    pww_pod_prop_array_floats(&b, SPA_PROP_SOFTVOLUMES, c->soft_volumes, 2);
    pww_pod_object_end(&b, &f);
    return b.fail ? 0 : b.off;
}
static void copy_float_array(const uint8_t *val, uint32_t size, float *out, uint32_t *count) {
    if (size < 8) return;
    uint32_t hdr[2]; memcpy(hdr, val, 8);
    if (hdr[0] != sizeof(float) || hdr[1] != SPA_TYPE_FLOAT) return;
    uint32_t n = (size - 8) / (uint32_t)sizeof(float);
    if (n > 2) n = 2;
    memcpy(out, val + 8, n * sizeof(float)); *count = n;
}
static void apply_props(struct pwn_client *c, const uint8_t *pod, uint32_t body) {
    int have_ch = 0, have_soft = 0;
    if (body < 8) return;
    for (size_t off = 16, end = 8u + body; off + 16 <= end;) {
        uint32_t hdr[4]; memcpy(hdr, pod + off, 16);
        uint32_t key = hdr[0], size = hdr[2], type = hdr[3];
        off += 8;
        if (off + 8 + size <= end) {
            const uint8_t *val = pod + off + 8;
            uint32_t u = 0; if (size >= 4) memcpy(&u, val, 4);
            if (key == SPA_PROP_VOLUME && type == SPA_TYPE_FLOAT && size >= 4) memcpy(&c->volume, val, 4);
            else if (key == SPA_PROP_MUTE && type == SPA_TYPE_BOOL && size >= 4) { c->mute = u != 0; have_ch = 1; }
            else if (key == SPA_PROP_CHANNELVOLUMES && type == SPA_TYPE_ARRAY) { copy_float_array(val, size, c->channel_volumes, &c->n_channel_volumes); have_ch = 1; }
            else if (key == SPA_PROP_SOFTMUTE && type == SPA_TYPE_BOOL && size >= 4) { c->soft_mute = u != 0; have_soft = 1; }
            else if (key == SPA_PROP_SOFTVOLUMES && type == SPA_TYPE_ARRAY) { copy_float_array(val, size, c->soft_volumes, &c->n_soft_volumes); have_soft = 1; }
        }
        off = (off + 8 + size + 7) & ~(size_t)7;
    }
    if (have_soft) c->have_soft_volume = 1; else if (have_ch) c->have_soft_volume = 0;
    update_gains(c);
}
static void push_kv(struct pww_build *b, const char *k, const char *v) { pww_pod_string(b, k); pww_pod_string(b, v); }

static void push_node_props(struct pww_build *b, struct pwn_client *c) {
    static const char *const kv[][2] = {
        { "media.type", "Audio" }, { "media.category", "Playback" }, { "media.role", "Music" },
        { "media.name", "Sounds" }, { "media.class", "Stream/Output/Audio" },
        { "node.name", NULL }, { "node.latency", "256/48000" }, { "node.autoconnect", "true" },
        { "node.want-driver", "true" }, { "stream.is-live", "true" },
    };
    for (size_t i = 0; i < sizeof(kv) / sizeof(kv[0]); i++) push_kv(b, kv[i][0], kv[i][1] ? kv[i][1] : c->node_name);
}
static int send_update(struct pwn_client *c) {
    static const uint32_t specs[][2] = {
        { SPA_PARAM_PROPINFO, UINT32_MAX }, { SPA_PARAM_PROPS, SPA_PARAM_INFO_WRITE },
        { SPA_PARAM_ENUMFORMAT, SPA_PARAM_INFO_READ }, { SPA_PARAM_FORMAT, SPA_PARAM_INFO_WRITE },
        { SPA_PARAM_PROCESSLATENCY, SPA_PARAM_INFO_WRITE },
    };
    uint8_t storage[8192]; struct pww_build b; struct pww_frame root, info;
    msg_begin(&b, &root, storage, sizeof(storage));
    uint32_t mask = SPA_NODE_CHANGE_MASK_FLAGS | SPA_NODE_CHANGE_MASK_PROPS | SPA_NODE_CHANGE_MASK_PARAMS;
    pww_pod_int(&b, (int32_t)mask); emit_params(&b, c->node_params, c->n_node_params);
    pww_pod_struct_begin(&b, &info);
    pww_pod_int(&b, 0); pww_pod_int(&b, 2); pww_pod_long(&b, mask); pww_pod_long(&b, SPA_NODE_FLAG_RT);
    pww_pod_int(&b, 10); push_node_props(&b, c);
    emit_param_infos(&b, c->node_params, c->n_node_params, specs, sizeof(specs) / sizeof(specs[0]));
    pww_pod_struct_end(&b, &info);
    return pww_message_send(&c->wire, &b, &root, c->node_proxy, PW_CLIENT_NODE_METHOD_UPDATE);
}
static int send_port_update(struct pwn_client *c, unsigned pid) {
    static const uint32_t specs[][2] = {
        { SPA_PARAM_ENUMFORMAT, SPA_PARAM_INFO_READ }, { SPA_PARAM_META, SPA_PARAM_INFO_READ },
        { SPA_PARAM_IO, SPA_PARAM_INFO_READ }, { SPA_PARAM_FORMAT, SPA_PARAM_INFO_WRITE },
        { SPA_PARAM_BUFFERS, SPA_PARAM_INFO_READ }, { SPA_PARAM_LATENCY, SPA_PARAM_INFO_WRITE },
        { SPA_PARAM_TAG, SPA_PARAM_INFO_WRITE }, { SPA_PARAM_CAPABILITY, 0 },
        { SPA_PARAM_PEERCAPABILITY, SPA_PARAM_INFO_WRITE | SPA_PARAM_INFO_READ },
    };
    uint8_t storage[12288]; struct pww_build b; struct pww_frame root, info;
    struct pwn_port *port = &c->ports[pid];
    msg_begin(&b, &root, storage, sizeof(storage));
    uint32_t mask = SPA_PORT_CHANGE_MASK_FLAGS | SPA_PORT_CHANGE_MASK_RATE | SPA_PORT_CHANGE_MASK_PROPS | SPA_PORT_CHANGE_MASK_PARAMS;
    pww_pod_int(&b, SPA_DIRECTION_OUTPUT); pww_pod_int(&b, (int32_t)pid); pww_pod_int(&b, (int32_t)mask);
    emit_params(&b, port->params, port->n_params);
    pww_pod_struct_begin(&b, &info);
    pww_pod_long(&b, mask); pww_pod_long(&b, 0); pww_pod_int(&b, 0); pww_pod_int(&b, 1); pww_pod_int(&b, 3);
    push_kv(&b, "port.group", "stream.0"); push_kv(&b, "format.dsp", "32 bit float mono audio");
    push_kv(&b, "audio.channel", pid == 0 ? "FL" : "FR");
    emit_param_infos(&b, port->params, port->n_params, specs, sizeof(specs) / sizeof(specs[0]));
    pww_pod_struct_end(&b, &info);
    return pww_message_send(&c->wire, &b, &root, c->node_proxy, PW_CLIENT_NODE_METHOD_PORT_UPDATE);
}
static int send_set_active(struct pwn_client *c, int active) {
    uint8_t storage[128]; struct pww_build b; struct pww_frame root;
    msg_begin(&b, &root, storage, sizeof(storage)); pww_pod_bool(&b, active);
    c->active_sent = active;
    return pww_message_send(&c->wire, &b, &root, c->node_proxy, PW_CLIENT_NODE_METHOD_SET_ACTIVE);
}
static int send_create_object(struct pwn_client *c) {
    uint8_t storage[2048]; struct pww_build b; struct pww_frame root, dict;
    msg_begin(&b, &root, storage, sizeof(storage));
    pww_pod_string(&b, "client-node"); pww_pod_string(&b, "PipeWire:Interface:ClientNode"); pww_pod_int(&b, 6);
    pww_pod_struct_begin(&b, &dict); pww_pod_int(&b, 10); push_node_props(&b, c); pww_pod_struct_end(&b, &dict);
    pww_pod_int(&b, (int32_t)c->node_proxy);
    return pww_message_send(&c->wire, &b, &root, 0, PW_CORE_METHOD_CREATE_OBJECT);
}
static int send_i32_msg(struct pwn_client *c, uint32_t id, uint32_t op, int count, int32_t a, int32_t bval) {
    uint8_t storage[128]; struct pww_build b; struct pww_frame root;
    msg_begin(&b, &root, storage, sizeof(storage));
    pww_pod_int(&b, a); if (count > 1) pww_pod_int(&b, bval);
    return pww_message_send(&c->wire, &b, &root, id, op);
}
static int send_client_props(struct pwn_client *c) {
    uint8_t storage[1024]; struct pww_build b; struct pww_frame root, dict;
    msg_begin(&b, &root, storage, sizeof(storage));
    pww_pod_struct_begin(&b, &dict); pww_pod_int(&b, 2);
    push_kv(&b, "application.name", c->app_name); push_kv(&b, "application.process.binary", "tomoe");
    pww_pod_struct_end(&b, &dict);
    return pww_message_send(&c->wire, &b, &root, 1, PW_CLIENT_METHOD_UPDATE_PROPERTIES);
}
static void trigger_targets(struct pwn_client *c, uint64_t nsec) {
    for (size_t i = 0; i < c->n_targets; i++) {
        struct pwn_target *t = &c->targets[i];
        if (!t->active || !t->activation || t->size < PW_ACT_MINIMUM || t->fd < 0) continue;
        uint8_t *a = t->activation;
        if (__atomic_sub_fetch((int32_t *)(a + PW_ACT_STATE + PW_STATE_PENDING), 1, __ATOMIC_ACQ_REL) != 0) continue;
        uint32_t sv = 0;
        if (t->size >= PW_ACT_SERVER_VERSION + 4) memcpy(&sv, a + PW_ACT_SERVER_VERSION, 4);
        if (sv >= 1) {
            uint32_t exp = PW_NODE_ACTIVATION_NOT_TRIGGERED;
            if (!__atomic_compare_exchange_n((uint32_t *)(a + PW_ACT_STATUS), &exp,
                    PW_NODE_ACTIVATION_TRIGGERED, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) continue;
        } else {
            __atomic_store_n((uint32_t *)(a + PW_ACT_STATUS), PW_NODE_ACTIVATION_TRIGGERED, __ATOMIC_RELEASE);
        }
        memcpy(a + PW_ACT_SIGNAL_TIME, &nsec, 8);
        eventfd_write1(t->fd);
    }
}
static void reset_resampler(struct pwn_client *c) {
    c->src_have = 0; c->src_base = 0; c->src_pos = 0; c->src_active = 0; c->src_ratio = 0;
}
static void resample_plan(struct pwn_client *c, uint32_t *requested, uint32_t *needed, int *resample) {
    uint32_t num = 1, denom = 48000;
    if (c->position) {
        memcpy(&num, (uint8_t *)c->position + SPA_CLOCK_RATE, 4);
        memcpy(&denom, (uint8_t *)c->position + SPA_CLOCK_RATE + 4, 4);
    }
    if (!num || !denom || denom == 48000u * num) { *needed = *requested; *resample = 0; return; }
    double ratio = 48000.0 * (double)num / (double)denom;
    if (!c->src_active || c->src_ratio != ratio) { reset_resampler(c); c->src_active = 1; c->src_ratio = ratio; }
    uint64_t keep = (uint64_t)c->src_pos;
    if (keep > c->src_base) {
        uint64_t d64 = keep - c->src_base;
        if (d64 > c->src_have) d64 = c->src_have;
        uint32_t drop = (uint32_t)d64;
        if (drop) {
            for (unsigned i = 0; i < 2; i++) memmove(c->src[i], c->src[i] + drop, (c->src_have - drop) * sizeof(float));
            c->src_base = keep; c->src_have -= drop;
        }
    }
    uint32_t frames = 0;
    for (;;) {
        double last = c->src_pos + (*requested > 0 ? (double)(*requested - 1) * ratio : 0.0);
        uint64_t end = c->src_base + c->src_have, want = (uint64_t)last + 2;
        frames = want > end ? (uint32_t)(want - end) : 0;
        if ((uint64_t)c->src_have + frames <= PWN_RING) break;
        uint64_t top = c->src_base + PWN_RING - 1;
        if (top <= (uint64_t)c->src_pos || ratio <= 0.0) { *requested = *needed = 0; *resample = 1; return; }
        uint32_t shrink = (uint32_t)(((double)top - c->src_pos) / ratio) + 1;
        if (!shrink || shrink >= *requested) { *requested = *needed = 0; *resample = 1; return; }
        *requested = shrink;
    }
    *needed = frames; *resample = 1;
}
static uint32_t port_requested(struct pwn_client *c, struct pwn_port *port) {
    if (port->ratematch) return port->ratematch->size;
    if (!c->position) return 0;
    uint32_t dur; memcpy(&dur, (uint8_t *)c->position + SPA_CLOCK_DURATION, 4);
    return dur;
}
static uint32_t mix(struct pwn_client *c) {
    int active = 0; uint32_t requested = 0, capacity = 0;
    for (unsigned i = 0; i < 2; i++) {
        struct pwn_port *port = &c->ports[i];
        if (!port->io || !port->n_slots) continue;
        active++;
        if (port->io->status == SPA_STATUS_HAVE_DATA) return SPA_STATUS_HAVE_DATA;
        uint32_t frames = port_requested(c, port);
        if (!frames) return SPA_STATUS_NEED_DATA;
        if (!requested || frames < requested) requested = frames;
        for (uint32_t k = 0; k < port->n_slots; k++) {
            uint32_t room = port->slots[k].maxsize / (uint32_t)sizeof(float);
            if (room && (!capacity || room < capacity)) capacity = room;
        }
    }
    if (!active) return SPA_STATUS_OK;
    if (capacity && requested > capacity) requested = capacity;
    if (!requested) return SPA_STATUS_NEED_DATA;
    uint32_t needed = requested; int resample = 0;
    resample_plan(c, &requested, &needed, &resample);
    if (!resample && c->src_active) reset_resampler(c);
    for (unsigned i = 0; i < 2; i++) {
        struct pwn_port *port = &c->ports[i];
        if (!port->io || !port->n_slots) continue;
        if (port->io->buffer_id < port->n_slots && port->n_free < port->n_slots)
            port->free_list[port->n_free++] = port->io->buffer_id;
        if (!port->n_free) {
            port->io->buffer_id = SPA_ID_INVALID; port->io->status = SPA_STATUS_NEED_DATA;
            return SPA_STATUS_NEED_DATA;
        }
    }
    struct pwn_buffer buf = { .requested = needed, .channels = 2 };
    struct pwn_slot *slots[2] = { NULL, NULL };
    for (unsigned i = 0; i < 2; i++) {
        struct pwn_port *port = &c->ports[i];
        if (!port->io || !port->n_slots) continue;
        uint32_t id = port->free_list[--port->n_free];
        slots[i] = &port->slots[id];
        port->io->buffer_id = id; port->io->status = SPA_STATUS_HAVE_DATA;
        if (resample) {
            buf.frames[i] = c->src[i] + c->src_have; buf.maxsize[i] = needed * (uint32_t)sizeof(float);
            buf.chunk[i] = &c->src_chunk[i]; c->src_chunk[i] = (struct pwn_chunk){ 0 };
        } else {
            buf.frames[i] = slots[i]->frames; buf.maxsize[i] = slots[i]->maxsize; buf.chunk[i] = slots[i]->chunk;
        }
    }
    if (c->ops.process) c->ops.process(c->data, &buf);
    if (!resample) {
        for (unsigned i = 0; i < 2; i++) if (slots[i]) apply_gain(slots[i]->frames, requested, c->gain[i]);
        return SPA_STATUS_HAVE_DATA;
    }
    for (unsigned i = 0; i < 2; i++) apply_gain(c->src[i] + c->src_have, needed, c->gain[i]);
    c->src_have += needed;
    double pos = c->src_pos;
    for (uint32_t n = 0; n < requested; n++, pos += c->src_ratio) {
        uint64_t idx = (uint64_t)pos;
        double frac = pos - (double)idx;
        uint32_t off = (uint32_t)(idx - c->src_base);
        for (unsigned i = 0; i < 2; i++)
            if (slots[i]) slots[i]->frames[n] = (float)((double)c->src[i][off] + ((double)c->src[i][off + 1] - (double)c->src[i][off]) * frac);
    }
    c->src_pos = pos;
    for (unsigned i = 0; i < 2; i++)
        if (slots[i]) *slots[i]->chunk = (struct pwn_chunk){ 0, requested * (uint32_t)sizeof(float), (int32_t)sizeof(float), 0 };
    return SPA_STATUS_HAVE_DATA;
}
static void process_cycle(struct pwn_client *c) {
    if (!c->activation || c->activation_size < PW_ACT_MINIMUM) return;
    uint8_t *a = c->activation;
    uint64_t nsec = now_ns();
    uint32_t exp = PW_NODE_ACTIVATION_TRIGGERED;
    if (!__atomic_compare_exchange_n((uint32_t *)(a + PW_ACT_STATUS), &exp,
            PW_NODE_ACTIVATION_AWAKE, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    memcpy(a + PW_ACT_AWAKE_TIME, &nsec, 8);
    __atomic_store_n((int32_t *)(a + PW_ACT_STATE + PW_STATE_STATUS), (int32_t)mix(c), __ATOMIC_RELEASE);
    exp = PW_NODE_ACTIVATION_AWAKE;
    if (__atomic_compare_exchange_n((uint32_t *)(a + PW_ACT_STATUS), &exp,
            PW_NODE_ACTIVATION_FINISHED, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        uint64_t fin = now_ns(); memcpy(a + PW_ACT_FINISH_TIME, &fin, 8);
    }
    trigger_targets(c, nsec);
}
static int remap_io(struct pwn_client *c, void **slot, uint32_t memid, uint32_t off, uint32_t size, size_t *out_sz) {
    pww_unmap(&c->wire, *slot); *slot = NULL;
    if (out_sz) *out_sz = 0;
    return memid == SPA_ID_INVALID ? 0 : pww_map_mem(&c->wire, memid, off, size, 1, -1, slot, out_sz);
}
static int handle_transport(struct pwn_client *c, struct pww_parse *p) {
    int64_t ridx, widx; uint32_t mem_id, offset, size;
    if (pww_parse_fd(p, &ridx) || pww_parse_fd(p, &widx) || pww_parse_int(p, &mem_id) ||
        pww_parse_int(p, &offset) || pww_parse_int(p, &size) || ridx == widx) return -EPROTO;
    int rfd = take_fd(c, ridx), wfd = take_fd(c, widx);
    if (rfd < 0 || wfd < 0) { if (rfd >= 0) close(rfd); if (wfd >= 0) close(wfd); return -EPROTO; }
    if (c->process_fd >= 0) close(c->process_fd);
    if (c->complete_fd >= 0) close(c->complete_fd);
    c->process_fd = rfd; c->complete_fd = wfd;
    int res = remap_io(c, &c->activation, mem_id, offset, size, &c->activation_size);
    if (res < 0) return res;
    if (c->activation && c->activation_size >= PW_ACT_MINIMUM)
        __atomic_store_n((uint32_t *)((uint8_t *)c->activation + PW_ACT_STATUS), PW_NODE_ACTIVATION_FINISHED, __ATOMIC_RELEASE);
    return 0;
}
static int handle_set_io(struct pwn_client *c, struct pww_parse *p) {
    uint32_t id, memid, offset, size;
    if (pww_parse_id(p, &id) || pww_parse_int(p, &memid) || pww_parse_int(p, &offset) || pww_parse_int(p, &size)) return -EPROTO;
    void **slot = id == SPA_IO_POSITION ? &c->position : id == SPA_IO_CLOCK ? &c->clock : NULL;
    if (!slot) return 0;
    int res = remap_io(c, slot, memid, offset, size, NULL);
    if (res < 0) return res;
    if (id == SPA_IO_POSITION && *slot && c->activation && c->activation_size >= 552) {
        uint32_t clk; memcpy(&clk, (uint8_t *)*slot + 4, 4);
        __atomic_store_n((uint32_t *)((uint8_t *)c->activation + 548), clk, __ATOMIC_RELEASE);
    }
    return 0;
}
static int handle_set_activation(struct pwn_client *c, struct pww_parse *p) {
    uint32_t node_id, memid, offset, size; int64_t idx;
    if (pww_parse_int(p, &node_id) || pww_parse_fd(p, &idx) || pww_parse_int(p, &memid) ||
        pww_parse_int(p, &offset) || pww_parse_int(p, &size)) return -EPROTO;
    size_t ti = 0;
    while (ti < c->n_targets && c->targets[ti].id != node_id) ti++;
    if (memid == SPA_ID_INVALID) {
        if (ti < c->n_targets) {
            pww_unmap(&c->wire, c->targets[ti].activation);
            if (c->targets[ti].fd >= 0) close(c->targets[ti].fd);
            c->targets[ti] = c->targets[--c->n_targets];
        }
        return 0;
    }
    int fd = take_fd(c, idx);
    if (fd < 0) return -EPROTO;
    if (ti == c->n_targets) {
        if (c->n_targets >= PWN_MAX_TARGETS) { close(fd); return -ENOSPC; }
        c->n_targets++;
    } else {
        pww_unmap(&c->wire, c->targets[ti].activation);
        if (c->targets[ti].fd >= 0) close(c->targets[ti].fd);
    }
    struct pwn_target *t = &c->targets[ti];
    *t = (struct pwn_target){ .id = node_id, .fd = -1 };
    int res = pww_map_mem(&c->wire, memid, offset, size, 1, -1, &t->activation, &t->size);
    if (res < 0) { close(fd); return res; }
    t->fd = fd; t->active = 1;
    return 0;
}
static int handle_use_buffers(struct pwn_client *c, struct pww_parse *p) {
    uint32_t dir, pid, mix_id, flags, n;
    if (pww_parse_int(p, &dir) || pww_parse_int(p, &pid) || pww_parse_int(p, &mix_id) ||
        pww_parse_int(p, &flags) || pww_parse_int(p, &n)) return -EPROTO;
    (void)mix_id;
    if (dir != SPA_DIRECTION_OUTPUT || pid >= 2) return -ENOTSUP;
    if (n > PWN_MAX_BUFFERS) return -ENOSPC;
    struct pwn_port *port = &c->ports[pid];
    port_clear(c, pid);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t mem_id, offset, size, n_metas, n_datas, type, data, dflags, mapoff, maxsize;
        if (pww_parse_int(p, &mem_id) || pww_parse_int(p, &offset) || pww_parse_int(p, &size) ||
            pww_parse_int(p, &n_metas)) return -EPROTO;
        if (n_metas > 8) return -ENOSPC;
        size_t meta_off = 0;
        for (uint32_t j = 0; j < n_metas; j++) {
            uint32_t mt, ms;
            if (pww_parse_id(p, &mt) || pww_parse_int(p, &ms)) return -EPROTO;
            meta_off += (ms + 7u) & ~7u;
        }
        if (pww_parse_int(p, &n_datas)) return -EPROTO;
        if (n_datas != 1) return -ENOTSUP;
        if (pww_parse_id(p, &type) || pww_parse_int(p, &data) || pww_parse_int(p, &dflags) ||
            pww_parse_int(p, &mapoff) || pww_parse_int(p, &maxsize) || mem_id == SPA_ID_INVALID) return -EPROTO;
        (void)dflags;
        void *base = NULL;
        int res = pww_map_mem(&c->wire, mem_id, offset, size, 0, (int)pid, &base, NULL);
        if (res < 0) return res;
        struct pwn_slot *b = &port->slots[i];
        b->chunk = (struct pwn_chunk *)((uint8_t *)base + meta_off);
        b->maxsize = maxsize;
        if (type == SPA_DATA_MEMID) {
            int fd = pww_mem_fd(&c->wire, data);
            if (fd < 0) return -ENODEV;
            if (!(b->frames = pww_map_fd(&c->wire, fd, mapoff, maxsize, 0, (int)pid))) return -ENOMEM;
        } else if (type == SPA_DATA_MEMPTR) b->frames = (float *)((uint8_t *)base + data);
        else return -ENOTSUP;
        port->free_list[i] = i;
    }
    port->n_slots = port->n_free = n;
    return 0;
}
static int handle_command(struct pwn_client *c, struct pww_parse *p) {
    uint32_t type, id;
    if (pww_parse_pod_object(p, &type, &id)) return -EPROTO;
    if (type != 0x30002) return 0;
    if (id == SPA_NODE_COMMAND_START) {
        if (c->activation && c->activation_size >= PW_ACT_MINIMUM)
            __atomic_store_n((uint32_t *)((uint8_t *)c->activation + PW_ACT_STATUS), PW_NODE_ACTIVATION_FINISHED, __ATOMIC_RELEASE);
        if (!c->streaming) { c->paused = 0; c->streaming = 1; report(c, PWN_STREAMING, 0); }
    } else if ((id == SPA_NODE_COMMAND_PAUSE || id == SPA_NODE_COMMAND_SUSPEND) && c->streaming && c->active_sent) {
        c->streaming = 0; c->paused = 1; report(c, PWN_CONNECTING, 0);
    }
    return 0;
}
static int node_param_changed(struct pwn_client *c, struct pww_parse *p) {
    uint32_t id, flags, type, body;
    if (pww_parse_id(p, &id) || pww_parse_int(p, &flags)) return -EPROTO;
    const uint8_t *pod = pww_parse_pod(p, &type, &body);
    if (!pod || type != SPA_TYPE_OBJECT) return 0;
    uint8_t tmp[256];
    if (id == SPA_PARAM_PROPS) {
        apply_props(c, pod, body);
        size_t len = build_props(c, tmp, sizeof(tmp));
        if (len) add_param(c->node_params, &c->n_node_params, 5, SPA_PARAM_PROPS, SPA_PARAM_INFO_READ, tmp, len);
    } else add_param(c->node_params, &c->n_node_params, 5, id, SPA_PARAM_INFO_READ, pod, 8 + body);
    int res = send_update(c);
    if (res < 0 || id != SPA_PARAM_PORTCONFIG) return res;
    size_t len = build_props(c, tmp, sizeof(tmp));
    if (!len) return 0;
    add_param(c->node_params, &c->n_node_params, 5, SPA_PARAM_PROPS, SPA_PARAM_INFO_READ, tmp, len);
    return send_update(c);
}
static int port_param_changed(struct pwn_client *c, struct pww_parse *p) {
    uint32_t dir, pid, id, flags, type, body;
    if (pww_parse_int(p, &dir) || pww_parse_int(p, &pid) || pww_parse_id(p, &id) || pww_parse_int(p, &flags)) return -EPROTO;
    const uint8_t *pod = pww_parse_pod(p, &type, &body);
    if (!pod || type != SPA_TYPE_OBJECT || dir != SPA_DIRECTION_OUTPUT || pid >= 2) return 0;
    add_param(c->ports[pid].params, &c->ports[pid].n_params, 9, id, SPA_PARAM_INFO_READ, pod, 8 + body);
    return send_port_update(c, pid);
}
static int handle_core_event(struct pwn_client *c, uint32_t opcode, struct pww_parse *p) {
    switch (opcode) {
    case PW_CORE_EVENT_PING: {
        uint32_t id, seq;
        if (pww_parse_int(p, &id) || pww_parse_int(p, &seq)) return -EPROTO;
        return send_i32_msg(c, 0, PW_CORE_METHOD_PONG, 2, (int32_t)id, (int32_t)seq);
    }
    case PW_CORE_EVENT_ERROR: {
        uint32_t id, seq, res, len; const char *msg;
        if (pww_parse_int(p, &id) || pww_parse_int(p, &seq) || pww_parse_int(p, &res) || pww_parse_string(p, &msg, &len)) return -EPROTO;
        return fault(c, id == 0 ? (int)(int32_t)res : -EIO);
    }
    case PW_CORE_EVENT_ADD_MEM: {
        uint32_t id, type, flags; int64_t idx;
        if (pww_parse_int(p, &id) || pww_parse_id(p, &type) || pww_parse_fd(p, &idx) || pww_parse_int(p, &flags)) return -EPROTO;
        int fd = take_fd(c, idx);
        if (fd < 0) return -EPROTO;
        int res = pww_mem_add(&c->wire, id, fd);
        if (res < 0) close(fd);
        return res;
    }
    case PW_CORE_EVENT_REMOVE_MEM: {
        uint32_t id;
        if (pww_parse_int(p, &id)) return -EPROTO;
        pww_mem_remove(&c->wire, id); return 0;
    }
    case PW_CORE_EVENT_BOUND_ID:
    case PW_CORE_EVENT_BOUND_PROPS: {
        uint32_t id, gid;
        if (pww_parse_int(p, &id) || pww_parse_int(p, &gid)) return -EPROTO;
        if (opcode == PW_CORE_EVENT_BOUND_PROPS && pww_parse_nested_dict(p)) return -EPROTO;
        if (id == c->node_proxy) { c->node_global = gid; c->bound = 1; c->paused = 1; }
        return 0;
    }
    default: return 0;
    }
}
static int handle_node_event(struct pwn_client *c, uint32_t opcode, struct pww_parse *p) {
    switch (opcode) {
    case PW_CLIENT_NODE_EVENT_TRANSPORT: return handle_transport(c, p);
    case PW_CLIENT_NODE_EVENT_SET_IO: return handle_set_io(c, p);
    case PW_CLIENT_NODE_EVENT_SET_ACTIVATION: return handle_set_activation(c, p);
    case PW_CLIENT_NODE_EVENT_PORT_USE_BUFFERS: return handle_use_buffers(c, p);
    case PW_CLIENT_NODE_EVENT_PORT_SET_IO: {
        uint32_t dir, pid, mix_id, id, memid, off, sz;
        if (pww_parse_int(p, &dir) || pww_parse_int(p, &pid) || pww_parse_int(p, &mix_id) ||
            pww_parse_id(p, &id) || pww_parse_int(p, &memid) || pww_parse_int(p, &off) || pww_parse_int(p, &sz)) return -EPROTO;
        (void)mix_id;
        if (dir != SPA_DIRECTION_OUTPUT || pid >= 2) return 0;
        if (id == SPA_IO_BUFFERS) return remap_io(c, (void **)&c->ports[pid].io, memid, off, sz, NULL);
        if (id == SPA_IO_RATEMATCH) return remap_io(c, (void **)&c->ports[pid].ratematch, memid, off, sz, NULL);
        return 0;
    }
    case PW_CLIENT_NODE_EVENT_SET_PARAM: return node_param_changed(c, p);
    case PW_CLIENT_NODE_EVENT_PORT_SET_PARAM: return port_param_changed(c, p);
    case PW_CLIENT_NODE_EVENT_COMMAND: return handle_command(c, p);
    default: return 0;
    }
}
static void client_reset(struct pwn_client *c) {
    if (c->wire.fd >= 0) close(c->wire.fd);
    if (c->process_fd >= 0) close(c->process_fd);
    if (c->complete_fd >= 0) close(c->complete_fd);
    c->wire.fd = c->process_fd = c->complete_fd = -1;
    for (size_t i = 0; i < c->wire.n_fds; i++) if (c->wire.fds[i] >= 0) close(c->wire.fds[i]);
    c->wire.n_fds = 0; c->wire.in_len = 0; c->wire.seq = 0;
    pww_unmap_all(&c->wire); pww_mem_clear(&c->wire);
    c->activation = c->position = c->clock = NULL; c->activation_size = 0;
    for (unsigned i = 0; i < 2; i++) {
        c->ports[i].io = NULL; c->ports[i].ratematch = NULL;
        c->ports[i].n_slots = c->ports[i].n_free = 0; c->ports[i].n_params = 0;
    }
    reset_resampler(c);
    c->volume = 1.0f; c->gain[0] = c->gain[1] = 1.0f;
    c->mute = c->soft_mute = c->have_soft_volume = 0; c->n_channel_volumes = c->n_soft_volumes = 0;
    for (size_t i = 0; i < c->n_targets; i++) if (c->targets[i].fd >= 0) close(c->targets[i].fd);
    memset(c->targets, 0, sizeof(c->targets));
    c->n_targets = c->n_node_params = 0;
    c->bound = c->active_sent = c->paused = c->streaming = c->faulted = 0;
    c->node_global = SPA_ID_INVALID;
}
static void prepare_params(struct pwn_client *c) {
    uint8_t buf[256]; struct pww_build b; struct pww_frame f;
    uint32_t pos[2] = { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR };
    pww_build_init(&b, buf, sizeof(buf));
    pww_pod_object_begin(&b, &f, SPA_TYPE_OBJECT_FORMAT, SPA_PARAM_ENUMFORMAT);
    pww_pod_prop_id(&b, SPA_FORMAT_MEDIATYPE, SPA_MEDIA_TYPE_AUDIO);
    pww_pod_prop_id(&b, SPA_FORMAT_MEDIASUBTYPE, SPA_MEDIA_SUBTYPE_RAW);
    pww_pod_prop_id(&b, SPA_FORMAT_AUDIO_FORMAT, SPA_AUDIO_FORMAT_F32);
    pww_pod_prop_int(&b, SPA_FORMAT_AUDIO_RATE, (int32_t)c->rate);
    pww_pod_prop_int(&b, SPA_FORMAT_AUDIO_CHANNELS, 2);
    pww_pod_prop_array_ids(&b, SPA_FORMAT_AUDIO_POSITION, pos, 2);
    pww_pod_object_end(&b, &f);
    if (!b.fail) add_param(c->node_params, &c->n_node_params, 5, SPA_PARAM_ENUMFORMAT, SPA_PARAM_INFO_READ, buf, b.off);
    size_t plen = build_props(c, buf, sizeof(buf));
    if (plen) add_param(c->node_params, &c->n_node_params, 5, SPA_PARAM_PROPS, SPA_PARAM_INFO_READ, buf, plen);
    for (unsigned step = 0; step < 4; step++) {
        uint32_t pid; pww_build_init(&b, buf, sizeof(buf));
        if (step == 0) {
            pid = SPA_PARAM_ENUMFORMAT; pww_pod_object_begin(&b, &f, SPA_TYPE_OBJECT_FORMAT, pid);
            pww_pod_prop_id(&b, SPA_FORMAT_MEDIATYPE, SPA_MEDIA_TYPE_AUDIO);
            pww_pod_prop_id(&b, SPA_FORMAT_MEDIASUBTYPE, SPA_MEDIA_SUBTYPE_DSP);
            pww_pod_prop_id(&b, SPA_FORMAT_AUDIO_FORMAT, SPA_AUDIO_FORMAT_F32P);
        } else if (step == 1) {
            pid = SPA_PARAM_META; pww_pod_object_begin(&b, &f, SPA_TYPE_OBJECT_PARAMMETA, pid);
            pww_pod_prop_id(&b, SPA_PARAM_META_TYPE, SPA_META_HEADER); pww_pod_prop_int(&b, SPA_PARAM_META_SIZE, 32);
        } else if (step == 2) {
            pid = SPA_PARAM_IO; pww_pod_object_begin(&b, &f, SPA_TYPE_OBJECT_PARAMIO, pid);
            pww_pod_prop_id(&b, SPA_PARAM_IO_ID, SPA_IO_BUFFERS); pww_pod_prop_int(&b, SPA_PARAM_IO_SIZE, 8);
        } else {
            pid = SPA_PARAM_BUFFERS; pww_pod_object_begin(&b, &f, SPA_TYPE_OBJECT_PARAMBUFFERS, pid);
            pww_pod_prop_int(&b, SPA_PARAM_BUFFERS_BUFFERS, 8); pww_pod_prop_int(&b, SPA_PARAM_BUFFERS_BLOCKS, 1);
            pww_pod_prop_int(&b, SPA_PARAM_BUFFERS_SIZE, 32768); pww_pod_prop_int(&b, SPA_PARAM_BUFFERS_STRIDE, 4);
        }
        pww_pod_object_end(&b, &f);
        if (!b.fail) for (unsigned i = 0; i < 2; i++)
            add_param(c->ports[i].params, &c->ports[i].n_params, 9, pid, SPA_PARAM_INFO_READ, buf, b.off);
    }
}
static int client_setup(struct pwn_client *c) {
    int res = pww_connect(&c->wire);
    if (res < 0) return res;
    c->node_proxy = 2; c->node_global = SPA_ID_INVALID;
    prepare_params(c);
    if ((res = send_i32_msg(c, 0, PW_CORE_METHOD_HELLO, 1, 4, 0)) < 0 || (res = send_client_props(c)) < 0 ||
        (res = send_create_object(c)) < 0 || (res = send_update(c)) < 0 || (res = send_port_update(c, 0)) < 0 ||
        (res = send_port_update(c, 1)) < 0 || (res = send_set_active(c, 1)) < 0) return res;
    return send_i32_msg(c, 0, PW_CORE_METHOD_SYNC, 2, 0, (int32_t)(0x40000000u | (c->wire.seq & 0x3fffffffu)));
}
static int dispatch_client(void *data, uint32_t id, uint32_t opcode, struct pww_parse *p) {
    struct pwn_client *c = data;
    return id == 0 ? handle_core_event(c, opcode, p) : id == c->node_proxy ? handle_node_event(c, opcode, p) : 0;
}
static void retry_sleep(struct pwn_client *c) {
    struct pollfd p = { .fd = c->wake, .events = POLLIN };
    if (poll(&p, 1, 1000) > 0 && (p.revents & POLLIN)) eventfd_read1(c->wake);
}
static void *client_thread(void *arg) {
    struct pwn_client *c = arg;
    sigset_t all, prev; sigfillset(&all); pthread_sigmask(SIG_SETMASK, &all, &prev);
    while (!c->quit) {
        int res = client_setup(c);
        if (res < 0) { report(c, PWN_RETRYING, res); retry_sleep(c); client_reset(c); continue; }
        report(c, PWN_CONNECTING, 0);
        while (!c->quit) {
            struct pollfd p[3] = { { c->wake, POLLIN, 0 }, { c->wire.fd, POLLIN, 0 }, { c->process_fd, POLLIN, 0 } };
            int ready = poll(p, (nfds_t)(c->process_fd >= 0 ? 3 : 2), -1);
            if (ready < 0) { if (errno == EINTR) continue; res = -errno; break; }
            if (p[0].revents & POLLIN) eventfd_read1(c->wake);
            if ((p[1].revents & (POLLIN | POLLHUP | POLLERR)) && (res = pww_recv(&c->wire, dispatch_client, c)) < 0) break;
            if (c->process_fd >= 0 && (p[2].revents & POLLIN)) { eventfd_read1(c->process_fd); process_cycle(c); }
            if (c->ops.active) {
                int want = c->streaming ? (c->ops.active(c->data) ? 1 : 0) : 1;
                if (want != c->active_sent && (res = send_set_active(c, want)) < 0) break;
            }
        }
        if (!c->quit) { if (!c->faulted) report(c, PWN_RETRYING, res); retry_sleep(c); }
        client_reset(c);
    }
    pthread_sigmask(SIG_SETMASK, &prev, NULL);
    return NULL;
}
struct pwn_client *pwn_start(const char *app_name, const char *node_name,
        unsigned rate, unsigned channels, const struct pwn_ops *ops, void *data) {
    struct pwn_client *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    *c = (struct pwn_client){
        .ops = *ops, .data = data, .app_name = app_name, .node_name = node_name,
        .rate = rate, .channels = channels, .wire = { .fd = -1 },
        .process_fd = -1, .complete_fd = -1, .wake = -1, .volume = 1.0f,
        .channel_volumes = { 1.0f, 1.0f }, .soft_volumes = { 1.0f, 1.0f }, .gain = { 1.0f, 1.0f },
    };
    c->src[0] = calloc(PWN_RING, sizeof(float)); c->src[1] = calloc(PWN_RING, sizeof(float));
    if (!c->src[0] || !c->src[1] || (c->wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) < 0 ||
            pthread_create(&c->thread, NULL, client_thread, c) != 0) {
        if (c->wake >= 0) close(c->wake);
        free(c->src[0]); free(c->src[1]); free(c); return NULL;
    }
    return c;
}
void pwn_wake(struct pwn_client *c) { if (c) eventfd_write1(c->wake); }
void pwn_stop(struct pwn_client *c) {
    if (!c) return;
    c->quit = 1; eventfd_write1(c->wake); pthread_join(c->thread, NULL);
    client_reset(c); close(c->wake); free(c->wire.in); free(c->src[0]); free(c->src[1]); free(c);
}
