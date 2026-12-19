#include "internal.h"
#include <fcntl.h>
#include <linux/netlink.h>
#include <poll.h>
#include <sys/mman.h>
#define listen socket_listen
#include <sys/socket.h>
#undef listen
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <drm/drm_fourcc.h>
#include "drm.h"
#include "presentation-time-protocol.h"

enum { PROP_CRTC_ID, PROP_MODE_ID, PROP_ACTIVE, PROP_GAMMA_LUT, PROP_GAMMA_LUT_SIZE,
    PROP_DEGAMMA_LUT, PROP_DEGAMMA_LUT_SIZE, PROP_CTM, PROP_VRR_ENABLED, PROP_FB_ID, PROP_SRC_X,
    PROP_SRC_Y, PROP_SRC_W, PROP_SRC_H, PROP_CRTC_X, PROP_CRTC_Y, PROP_CRTC_W, PROP_CRTC_H,
    PROP_IN_FENCE_FD, PROP_TYPE, PROP_IN_FORMATS, PROP_ZPOS, PROP_ALPHA, PROP_BLEND_MODE,
    PROP_COLOR_ENCODING, PROP_COLOR_RANGE, PROP_VRR_CAPABLE, PROP_NON_DESKTOP, PROP_EDID,
    PROP_LINK_STATUS, PROP_COUNT };

static const char *const prop_names[PROP_COUNT] = { "CRTC_ID", "MODE_ID", "ACTIVE", "GAMMA_LUT",
    "GAMMA_LUT_SIZE", "DEGAMMA_LUT", "DEGAMMA_LUT_SIZE", "CTM", "VRR_ENABLED", "FB_ID", "SRC_X",
    "SRC_Y", "SRC_W", "SRC_H", "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H", "IN_FENCE_FD", "type",
    "IN_FORMATS", "zpos", "alpha", "pixel blend mode", "COLOR_ENCODING", "COLOR_RANGE",
    "vrr_capable", "non-desktop", "EDID", "link-status" };
struct props {
    uint32_t id[PROP_COUNT];
    uint64_t value[PROP_COUNT];
};

struct plane {
    uint32_t id, type, possible_crtcs;
    struct props props;
    bool zpos_mutable, has_blend_premulti, has_encoding_bt601, has_range_limited;
    uint64_t zpos_min, zpos_max;
    uint64_t blend_premulti, encoding_bt601, range_limited;
    struct format_set formats;
};

struct crtc {
    uint32_t id;
    struct plane *primary, *cursor;
    struct plane *overlay[SCREEN_OVERLAYS];
    size_t overlay_count;
    struct props props;
    struct connector *owner;
    uint32_t mode_blob, gamma_blob, degamma_blob, ctm_blob;
    drm_mode_info mode;
    bool active, leased;
    size_t gamma_size, degamma_size;
};

struct dumb {
    uint32_t handle, pitch;
    uint64_t size;
    uint8_t *map;
};

enum { CURSOR_SLOTS = 4, CURSOR_PENDING = 8 };

struct connector {
    struct screen screen;
    struct kms *kms;
    uint32_t id;
    struct props props;
    uint32_t possible_crtcs;
    struct crtc *crtc, *kernel_crtc;
    struct buffer *queued, *current;
    bool flip_pending, present_pending;
    size_t flip_seq;
    struct buffer *overlay_shown[SCREEN_OVERLAYS], *overlay_pending[SCREEN_OVERLAYS];
    struct dumb cursor_bo[CURSOR_SLOTS];
    uint32_t cursor_fb[CURSOR_SLOTS];
    int64_t cursor_retire_at[CURSOR_SLOTS];
    struct cursor_commit {
        uint64_t seq;
        int64_t input_oldest, input_newest;
        int slot;
        bool flip;
    } cursor_pending[CURSOR_PENDING];
    int64_t cursor_input_oldest, cursor_input_newest;
    int cursor_pending_count, cursor_front, cursor_shown, cursor_x, cursor_y, cursor_hot_x, cursor_hot_y;
    uint64_t cursor_seq, cursor_shown_seq;
    bool cursor_on, cursor_dirty, cursor_inflight, cursor_upload_pending;
    bool redraw, flip_async;
    bool async_refused;
    struct ns_timer cursor_timer;
    drm_mode_info wake_target, wake_light;
    bool waking, wake_due, dark, relight;
    uint64_t edid_sum;
    struct wl_event_source *wake_timer, *flip_timer;
    struct wl_list link;
};

struct non_desktop {
    struct lease_connector base;
    struct props props;
    struct crtc *crtc, *kernel_crtc;
    uint64_t edid_sum;
};

struct plan;
struct kms {
    struct tomoe *server;
    int fd, device;
    dev_t devnum;
    bool atomic, async_atomic, modifiers, started;
    int last_ret;
    uint64_t cursor_width, cursor_height;
    unsigned wake_ms;
    struct wl_event_source *source, *monitor_source;
    int monitor_fd;
    struct crtc *crtcs;
    size_t crtc_count;
    struct drm_color_lut *lut;
    size_t lut_capacity;
    struct plane *planes;
    size_t plane_count;
    struct wl_list connectors, fbs, non_desktop;
    struct screen_impl impl;
    struct plan *plans;
    size_t plans_capacity;
    struct drm_atomic req;
    bool req_busy;
};

static const struct screen_impl connector_impl;
static void flip_armed(struct connector *c);
static void flip_disarmed(struct connector *c);
static int flip_watchdog(void *data);
static void cursor_queue(struct connector *c);
static void cursor_retry(struct connector *c);
static void cursor_submitted(struct connector *c, bool flip);
static void cursor_completed(struct connector *c, bool flip, int64_t when);
static void cursor_settle(struct connector *c, bool off);
static void overlay_promote(struct connector *c);

#define CURSOR_EVENT(kms) ((void *)((uintptr_t)(kms) | 1))
enum { CURSOR_LEAD_NS = 1000000 };

static void props_read(int fd, uint32_t object, uint32_t type, struct props *props) {
    struct drm_object_props *list = drm_object_props_get(fd, object, type);
    if (!list) return;
    for (uint32_t i = 0; i < list->count; i++) {
        struct drm_prop *prop = drm_prop_get(fd, list->ids[i]);
        if (!prop) continue;
        for (int p = 0; p < PROP_COUNT; p++) {
            if (strcmp(prop->name, prop_names[p])) continue;
            props->id[p] = prop->id;
            props->value[p] = list->values[i];
        }
        drm_prop_free(prop);
    }
    drm_object_props_free(list);
}

static void plane_props_read(int fd, struct plane *plane) {
    props_read(fd, plane->id, DRM_MODE_OBJECT_PLANE, &plane->props);
    struct drm_object_props *list = drm_object_props_get(fd, plane->id,
        DRM_MODE_OBJECT_PLANE);
    if (!list) return;
    for (uint32_t i = 0; i < list->count; i++) {
        struct drm_prop *prop = drm_prop_get(fd, list->ids[i]);
        if (!prop) continue;
        bool mutable_prop = !(prop->flags & DRM_MODE_PROP_IMMUTABLE);
        if (!strcmp(prop->name, "zpos")) {
            plane->zpos_mutable = mutable_prop;
            if ((prop->flags & DRM_MODE_PROP_RANGE) && prop->count_values >= 2) {
                plane->zpos_min = prop->values[0];
                plane->zpos_max = prop->values[1];
            } else {
                plane->zpos_min = plane->zpos_max = list->values[i];
            }
        } else if (mutable_prop && !strcmp(prop->name, "pixel blend mode")) {
            for (int e = 0; e < prop->count_enums; e++)
                if (!strcmp(prop->enums[e].name, "Pre-multiplied")) {
                    plane->blend_premulti = prop->enums[e].value;
                    plane->has_blend_premulti = true;
                }
        } else if (mutable_prop && !strcmp(prop->name, "COLOR_ENCODING")) {
            for (int e = 0; e < prop->count_enums; e++)
                if (!strcmp(prop->enums[e].name, "ITU-R BT.601 YCbCr")) {
                    plane->encoding_bt601 = prop->enums[e].value;
                    plane->has_encoding_bt601 = true;
                }
        } else if (mutable_prop && !strcmp(prop->name, "COLOR_RANGE")) {
            for (int e = 0; e < prop->count_enums; e++)
                if (!strcmp(prop->enums[e].name, "YCbCr limited range")) {
                    plane->range_limited = prop->enums[e].value;
                    plane->has_range_limited = true;
                }
        }
        drm_prop_free(prop);
    }
    drm_object_props_free(list);
}

static void fb_destroy(struct addon *addon) {
    struct buffer *buffer = wl_container_of(addon, buffer, kms_fb.addon);
    const struct kms *kms = addon->owner;
    drm_fb_remove(kms->fd, buffer->kms_fb.id);
    wl_list_remove(&buffer->kms_fb.link);
    addon_finish(addon);
    buffer->kms_fb.id = 0;
}

static uint32_t fb_for(struct kms *kms, struct buffer *buffer) {
    if (buffer->kms_fb.id)
        return buffer->kms_fb.addon.owner == kms ? buffer->kms_fb.id : 0;
    struct dmabuf_attributes dmabuf;
    if (!buffer_get_dmabuf(buffer, &dmabuf)) return 0;
    uint32_t handles[4] = {0}, pitches[4] = {0}, offsets[4] = {0};
    uint64_t modifiers[4] = {0};
    if (dmabuf.n_planes <= 0 || dmabuf.n_planes > 4) return 0;
    for (int i = 0; i < dmabuf.n_planes; i++) {
        if (!drm_prime_fd_to_handle(kms->fd, dmabuf.fd[i], &handles[i])) {
            for (int k = 0; k < i; k++) {
                bool shared = false;
                for (int j = 0; j < k; j++) shared |= handles[j] == handles[k];
                if (!shared && handles[k]) drm_prime_close_handle(kms->fd, handles[k]);
            }
            return 0;
        }
        pitches[i] = dmabuf.stride[i];
        offsets[i] = dmabuf.offset[i];
        modifiers[i] = dmabuf.modifier;
    }
    uint32_t id = 0;
    bool explicit = dmabuf.modifier != DRM_FORMAT_MOD_INVALID;
    bool added;
    if (explicit && kms->modifiers)
        added = drm_fb_add(kms->fd, dmabuf.width, dmabuf.height, dmabuf.format, handles,
            pitches, offsets, modifiers, &id, true);
    else if (explicit && dmabuf.modifier != DRM_FORMAT_MOD_LINEAR)
        added = false;
    else
        added = drm_fb_add(kms->fd, dmabuf.width, dmabuf.height, dmabuf.format, handles,
            pitches, offsets, NULL, &id, false);
    for (int i = 0; i < dmabuf.n_planes; i++) {
        bool shared = false;
        for (int j = 0; j < i; j++) shared |= handles[j] == handles[i];
        if (!shared && handles[i]) drm_prime_close_handle(kms->fd, handles[i]);
    }
    if (!added || !id) return 0;
    buffer->kms_fb.id = id;
    addon_init(&buffer->kms_fb.addon, &buffer->addons, kms, fb_destroy);
    wl_list_insert(&kms->fbs, &buffer->kms_fb.link);
    return id;
}

static int32_t refresh_mhz(const drm_mode_info *mode) {
    if (!mode->htotal || !mode->vtotal) return 0;
    int64_t refresh = ((int64_t)mode->clock * 1000000 / mode->htotal + mode->vtotal / 2) /
        mode->vtotal;
    if (mode->flags & DRM_MODE_FLAG_INTERLACE) refresh *= 2;
    if (mode->flags & DRM_MODE_FLAG_DBLSCAN) refresh /= 2;
    if (mode->vscan > 1) refresh /= mode->vscan;
    return (int32_t)refresh;
}

static void mode_text(char *out, size_t size, const drm_mode_info *mode) {
    int32_t refresh = refresh_mhz(mode);
    snprintf(out, size, "%ux%u@%d.%03d Hz (%u kHz, h %u %u %u %u, v %u %u %u %u, flags 0x%x, "
        "type 0x%x%s)", mode->hdisplay, mode->vdisplay, refresh / 1000, refresh % 1000, mode->clock,
        mode->hdisplay, mode->hsync_start, mode->hsync_end, mode->htotal, mode->vdisplay,
        mode->vsync_start, mode->vsync_end, mode->vtotal, mode->flags, mode->type,
        (mode->type & DRM_MODE_TYPE_PREFERRED) ? ", preferred" : "");
}

static char *edid_string(const uint8_t *text) {
    char buffer[14] = {0};
    for (int i = 0; i < 13 && text[i] != '\n'; i++) buffer[i] = (char)text[i];
    for (int i = (int)strlen(buffer) - 1; i >= 0 && buffer[i] == ' '; i--) buffer[i] = '\0';
    return buffer[0] ? strdup(buffer) : NULL;
}

static void parse_edid(char **make_out, char **model, char **serial, const uint8_t *edid,
        size_t size) {
    if (size < 128) return;
    char make[4] = { (char)('A' + ((edid[8] >> 2) & 0x1f) - 1),
        (char)('A' + (((edid[8] & 0x3) << 3) | (edid[9] >> 5)) - 1),
        (char)('A' + (edid[9] & 0x1f) - 1), 0 };
    *make_out = strdup(make);
    for (int i = 0; i < 4; i++) {
        const uint8_t *d = edid + 54 + i * 18;
        if (d[0] || d[1]) continue;
        if (d[3] == 0xfc && !*model) *model = edid_string(d + 5);
        if (d[3] == 0xff && !*serial) *serial = edid_string(d + 5);
    }
    if (!*model && asprintf(model, "0x%04X", edid[10] | edid[11] << 8) < 0)
        *model = NULL;
}

static void add_format(void *data, uint32_t format, uint64_t modifier) {
    format_set_add(data, format, modifier);
}

static void read_formats(struct kms *kms, struct plane *plane) {
    struct drm_blob *blob = plane->props.id[PROP_IN_FORMATS] && kms->modifiers ?
        drm_blob_get(kms->fd, (uint32_t)plane->props.value[PROP_IN_FORMATS]) : NULL;
    if (blob) {
        drm_formats_blob_walk(blob, add_format, &plane->formats);
        drm_blob_free(blob);
        return;
    }
    struct drm_plane_info *info = drm_plane_get(kms->fd, plane->id);
    for (int i = 0; info && i < info->count_formats; i++) {
        format_set_add(&plane->formats, info->formats[i], DRM_FORMAT_MOD_INVALID);
        format_set_add(&plane->formats, info->formats[i], DRM_FORMAT_MOD_LINEAR);
    }
    drm_plane_free(info);
}

static bool read_resources(struct kms *kms) {
    struct drm_res *res = drm_res_get(kms->fd);
    struct drm_plane_res *planes = res ? drm_plane_res_get(kms->fd) : NULL;
    if (!planes) {
        drm_res_free(res);
        return false;
    }
    kms->crtc_count = (size_t)res->count_crtcs;
    kms->crtcs = calloc(kms->crtc_count, sizeof(*kms->crtcs));
    kms->plane_count = (size_t)planes->count;
    kms->planes = calloc(kms->plane_count, sizeof(*kms->planes));
    bool ok = kms->crtcs && kms->planes;
    size_t lut_capacity = 0;
    for (size_t i = 0; ok && i < kms->crtc_count; i++) {
        struct crtc *crtc = &kms->crtcs[i];
        crtc->id = res->crtcs[i];
        props_read(kms->fd, crtc->id, DRM_MODE_OBJECT_CRTC, &crtc->props);
        crtc->gamma_size = (size_t)crtc->props.value[PROP_GAMMA_LUT_SIZE];
        if (!crtc->gamma_size) {
            struct drm_crtc *info = drm_crtc_get(kms->fd, crtc->id);
            crtc->gamma_size = info ? (size_t)info->gamma_size : 0;
            drm_crtc_free(info);
        }
        crtc->degamma_size = kms->atomic && crtc->props.id[PROP_GAMMA_LUT] &&
            crtc->props.id[PROP_DEGAMMA_LUT] && crtc->props.id[PROP_CTM] ?
            (size_t)crtc->props.value[PROP_DEGAMMA_LUT_SIZE] : 0;
        if (kms->atomic && crtc->props.id[PROP_GAMMA_LUT] && crtc->gamma_size > lut_capacity)
            lut_capacity = crtc->gamma_size;
        if (crtc->degamma_size > lut_capacity) lut_capacity = crtc->degamma_size;
    }
    if (lut_capacity && lut_capacity <= UINT32_MAX / sizeof(*kms->lut)) {
        kms->lut = malloc(lut_capacity * sizeof(*kms->lut));
        if (kms->lut) kms->lut_capacity = lut_capacity;
    }
    for (size_t i = 0; ok && i < kms->plane_count; i++) {
        struct plane *plane = &kms->planes[i];
        struct drm_plane_info *info = drm_plane_get(kms->fd, planes->planes[i]);
        if (!info) continue;
        plane->id = info->id;
        plane->possible_crtcs = info->possible_crtcs;
        drm_plane_free(info);
        plane_props_read(kms->fd, plane);
        plane->type = (uint32_t)plane->props.value[PROP_TYPE];
        read_formats(kms, plane);
        struct crtc *overlay_target = NULL;
        for (size_t c = 0; c < kms->crtc_count; c++) {
            struct crtc *crtc = &kms->crtcs[c];
            if (!(plane->possible_crtcs & (1u << c))) continue;
            if (plane->type == DRM_PLANE_TYPE_PRIMARY && !crtc->primary) {
                crtc->primary = plane;
                break;
            }
            if (plane->type == DRM_PLANE_TYPE_CURSOR && !crtc->cursor) {
                crtc->cursor = plane;
                break;
            }
            if (plane->type == DRM_PLANE_TYPE_OVERLAY &&
                    crtc->overlay_count < SCREEN_OVERLAYS &&
                    (!overlay_target || crtc->overlay_count < overlay_target->overlay_count))
                overlay_target = crtc;
        }
        if (overlay_target)
            overlay_target->overlay[overlay_target->overlay_count++] = plane;
    }
    drm_plane_res_free(planes);
    drm_res_free(res);
    return ok;
}

static struct crtc *pick_crtc_excluding(struct connector *c, uint64_t claimed) {
    if (c->crtc) return c->crtc;
    if (c->kernel_crtc && !c->kernel_crtc->owner && !c->kernel_crtc->leased &&
            c->kernel_crtc->primary) {
        size_t idx = (size_t)(c->kernel_crtc - c->kms->crtcs);
        if (idx >= 64 || !(claimed & (1ULL << idx))) return c->kernel_crtc;
    }
    for (size_t i = 0; i < c->kms->crtc_count; i++) {
        struct crtc *crtc = &c->kms->crtcs[i];
        if ((i < 64 && (claimed & (1ULL << i))) || crtc->owner || crtc->leased || !crtc->primary)
            continue;
        if (c->possible_crtcs & (1u << i)) return crtc;
    }
    return NULL;
}

static struct crtc *pick_crtc(struct connector *c) {
    return pick_crtc_excluding(c, 0);
}

static bool mode_for(struct connector *c, const struct screen_state *state, drm_mode_info *out) {
    if (!(state->committed & SCREEN_MODE)) {
        if (c->crtc && c->crtc->active) {
            *out = c->waking ? c->wake_target : c->crtc->mode;
            return true;
        }
        if (!c->screen.current_mode) return false;
        *out = *(drm_mode_info *)c->screen.current_mode->data;
        return true;
    }
    if (state->mode_type == SCREEN_MODE_FIXED && state->mode) {
        *out = *(drm_mode_info *)state->mode->data;
        return true;
    }
    struct screen_mode *mode;
    wl_list_for_each(mode, &c->screen.modes, link) {
        if (mode->width != state->custom_mode.width || mode->height != state->custom_mode.height ||
                (state->custom_mode.refresh && abs(mode->refresh - state->custom_mode.refresh) > 1000))
            continue;
        *out = *(drm_mode_info *)mode->data;
        return true;
    }
    return false;
}

static int sync_file(const struct screen_state *state) {
    if (!(state->committed & SCREEN_WAIT) || !state->wait_timeline) return -1;
    return timeline_export_sync_file(state->wait_timeline, state->wait_point);
}

static bool enabled_after(const struct connector *c, const struct screen_state *state) {
    return !c->screen.power_off &&
        ((state->committed & SCREEN_ENABLED) ? state->enabled : c->screen.enabled);
}

static uint32_t lut_blob(struct kms *kms, const uint16_t *red, const uint16_t *green,
        const uint16_t *blue, size_t size) {
    if (!size || size > kms->lut_capacity) return 0;
    struct drm_color_lut *lut = kms->lut;
    for (size_t i = 0; i < size; i++)
        lut[i] = (struct drm_color_lut){ .red = red[i], .green = green[i], .blue = blue[i] };
    uint32_t blob = 0;
    drm_blob_create(kms->fd, lut, size * sizeof(*lut), &blob);
    return blob;
}

static uint32_t gamma_blob(struct kms *kms, const struct screen_state *state) {
    size_t n = state->gamma_size;
    return state->gamma ?
        lut_blob(kms, state->gamma, state->gamma + n, state->gamma + n * 2, n) : 0;
}

static uint32_t ctm_blob(struct kms *kms, const struct profile *profile) {
    struct drm_color_ctm ctm;
    memcpy(ctm.matrix, profile->ctm, sizeof(ctm.matrix));
    uint32_t blob = 0;
    drm_blob_create(kms->fd, &ctm, sizeof(ctm), &blob);
    return blob;
}

static FILE *trace;

static void add(struct drm_atomic *req, uint32_t object, const struct props *props, int prop,
        uint64_t value) {
    if (!props->id[prop]) return;
    drm_atomic_add(req, object, props->id[prop], value);
    if (trace) fprintf(trace, " %u.%s=%llu", object, prop_names[prop], (unsigned long long)value);
}

static void plane_set(struct drm_atomic *req, struct plane *plane, uint32_t crtc, uint32_t fb,
        int x, int y, int width, int height, int src_x, int src_y, int src_width, int src_height) {
    add(req, plane->id, &plane->props, PROP_FB_ID, fb);
    add(req, plane->id, &plane->props, PROP_CRTC_ID, fb ? crtc : 0);
    add(req, plane->id, &plane->props, PROP_SRC_X, (uint64_t)(uint32_t)src_x);
    add(req, plane->id, &plane->props, PROP_SRC_Y, (uint64_t)(uint32_t)src_y);
    add(req, plane->id, &plane->props, PROP_SRC_W, (uint64_t)(uint32_t)src_width);
    add(req, plane->id, &plane->props, PROP_SRC_H, (uint64_t)(uint32_t)src_height);
    add(req, plane->id, &plane->props, PROP_CRTC_X, (uint64_t)(int64_t)x);
    add(req, plane->id, &plane->props, PROP_CRTC_Y, (uint64_t)(int64_t)y);
    add(req, plane->id, &plane->props, PROP_CRTC_W, (uint64_t)width);
    add(req, plane->id, &plane->props, PROP_CRTC_H, (uint64_t)height);
    if (fb) {
        if (plane->props.id[PROP_ALPHA] && !(plane->type == DRM_PLANE_TYPE_CURSOR))
            add(req, plane->id, &plane->props, PROP_ALPHA, 0xffff);
        if (plane->has_blend_premulti)
            add(req, plane->id, &plane->props, PROP_BLEND_MODE, plane->blend_premulti);
        if (plane->has_encoding_bt601)
            add(req, plane->id, &plane->props, PROP_COLOR_ENCODING, plane->encoding_bt601);
        if (plane->has_range_limited)
            add(req, plane->id, &plane->props, PROP_COLOR_RANGE, plane->range_limited);
    }
}

static bool zpos_underlay_plan(const struct crtc *crtc, size_t slots, size_t under_count,
        size_t over_count, uint64_t *primary_zpos) {
    if (!under_count || under_count + over_count > slots) return false;
    const struct plane *pri = crtc->primary;
    if (!pri->props.id[PROP_ZPOS]) return false;
    uint64_t pz = pri->zpos_mutable ?
        (pri->zpos_min > under_count ? pri->zpos_min : under_count) : pri->props.value[PROP_ZPOS];
    if (pri->zpos_mutable && pz > pri->zpos_max) return false;
    if (pz < under_count) return false;
    size_t below = 0, above = 0;
    for (size_t k = 0; k < slots; k++) {
        const struct plane *ovl = crtc->overlay[k];
        if (ovl->zpos_mutable && ovl->zpos_min < pz && below < under_count) {
            if (ovl->zpos_min + below >= pz || ovl->zpos_min + below > ovl->zpos_max) continue;
            below++;
        } else if (!ovl->props.id[PROP_ZPOS] ||
                (ovl->zpos_mutable ? ovl->zpos_max > pz : ovl->props.value[PROP_ZPOS] > pz)) {
            above++;
        }
    }
    if (below < under_count || above < over_count) return false;
    *primary_zpos = pz;
    return true;
}

static void overlay_commit(struct connector *c, const struct screen_state *state) {
    for (size_t k = 0; k < SCREEN_OVERLAYS; k++) {
        buffer_unlock(c->overlay_pending[k]);
        c->overlay_pending[k] = k < state->overlay_count && state->overlays[k].buffer ?
            buffer_lock(state->overlays[k].buffer) : NULL;
    }
}

static void overlay_promote(struct connector *c) {
    for (size_t k = 0; k < SCREEN_OVERLAYS; k++) {
        buffer_unlock(c->overlay_shown[k]);
        c->overlay_shown[k] = c->overlay_pending[k];
        c->overlay_pending[k] = NULL;
    }
}

static bool cursor_visible(const struct connector *c) {
    return c->cursor_on && c->cursor_fb[c->cursor_front];
}

static void cursor_plane_set(struct drm_atomic *req, struct connector *c, struct crtc *crtc) {
    int width = (int)c->kms->cursor_width, height = (int)c->kms->cursor_height;
    if (cursor_visible(c))
        plane_set(req, crtc->cursor, crtc->id, c->cursor_fb[c->cursor_front], c->cursor_x,
            c->cursor_y, width, height, 0, 0, width << 16, height << 16);
    else
        plane_set(req, crtc->cursor, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
}

struct plan {
    struct crtc *crtc;
    drm_mode_info mode, target;
    uint32_t mode_blob, gamma_blob, degamma_blob, ctm_blob, fb;
    int fence, overlay_fence[SCREEN_OVERLAYS];
    bool enable, modeset, gamma, profile, wake, async;
};

static int drm_event(int fd, uint32_t mask, void *data);

static void drain_flips(struct kms *kms, struct screen_update *updates, size_t count) {
    for (size_t i = 0; i < count; i++) {
        struct connector *c = wl_container_of(updates[i].output, c, screen);
        for (int tries = 0; c->flip_pending && tries < 10; tries++) {
            struct pollfd pfd = { .fd = kms->fd, .events = POLLIN };
            if (poll(&pfd, 1, 100) > 0) drm_event(kms->fd, 0, kms);
        }
    }
}

static void wake_arm(struct connector *c, unsigned ms) {
    if (c->wake_timer) wl_event_source_timer_update(c->wake_timer, (int)ms);
}

static int wake_fire(void *data) {
    struct connector *c = data;
    if (!c->waking) return 0;
    c->wake_due = true;
    screen_schedule_frame(&c->screen);
    return 0;
}

static uint64_t edid_sum(int fd, const struct props *props) {
    struct drm_blob *blob = props->value[PROP_EDID] ?
        drm_blob_get(fd, (uint32_t)props->value[PROP_EDID]) : NULL;
    if (!blob) return 0;
    uint64_t sum = 14695981039346656037ULL ^ blob->length;
    for (uint32_t i = 0; i < blob->length; i++)
        sum = (sum ^ ((const uint8_t *)blob->data)[i]) * 1099511628211ULL;
    drm_blob_free(blob);
    return sum;
}

static const char *link_status(const struct props *props) {
    if (!props->id[PROP_LINK_STATUS]) return "absent";
    return props->value[PROP_LINK_STATUS] == DRM_MODE_LINK_STATUS_GOOD ? "good" : "bad";
}

static bool probe_sink(struct connector *c) {
    struct drm_connector *info = drm_connector_get(c->kms->fd, c->id, true);
    props_read(c->kms->fd, c->id, DRM_MODE_OBJECT_CONNECTOR, &c->props);
    const drm_mode_info *light = info && info->count_modes ? &info->modes[0] : NULL;
    for (int i = 0; info && i < info->count_modes; i++) {
        if (!(info->modes[i].type & DRM_MODE_TYPE_PREFERRED)) continue;
        light = &info->modes[i];
        break;
    }
    char mode[192] = "none";
    if (light) {
        c->wake_light = *light;
        mode_text(mode, sizeof(mode), light);
    }
    tomoe_log(LOG_INFO, "tomoe: kms %s probed before lighting: %s, %d modes, preferred %s, "
        "link-status %s", c->screen.name, !info ? "unreadable" :
        info->connection == DRM_MODE_CONNECTED ? "connected" : "not connected",
        info ? info->count_modes : 0, mode, link_status(&c->props));
    drm_connector_free(info);
    return light != NULL;
}

static bool sink_lit(struct connector *c) {
    struct props connector = {0}, crtc = {0};
    props_read(c->kms->fd, c->id, DRM_MODE_OBJECT_CONNECTOR, &connector);
    if (!connector.value[PROP_CRTC_ID]) return false;
    props_read(c->kms->fd, (uint32_t)connector.value[PROP_CRTC_ID], DRM_MODE_OBJECT_CRTC, &crtc);
    return crtc.value[PROP_ACTIVE] != 0;
}

static void probe_dark(struct screen_update *updates, size_t count) {
    for (size_t i = 0; i < count; i++) {
        struct connector *c = wl_container_of(updates[i].output, c, screen);
        c->dark = enabled_after(c, &updates[i].base) && !c->waking &&
            (c->relight || (!c->crtc && !sink_lit(c))) && probe_sink(c);
    }
}

static void log_kernel_state(struct connector *c, const char *label) {
    struct props connector = {0}, crtc = {0};
    props_read(c->kms->fd, c->id, DRM_MODE_OBJECT_CONNECTOR, &connector);
    struct drm_connector *info = drm_connector_get(c->kms->fd, c->id, false);
    const char *connection = !info ? "unreadable" : info->connection == DRM_MODE_CONNECTED ?
        "connected" : info->connection == DRM_MODE_DISCONNECTED ? "disconnected" : "unknown";
    drm_connector_free(info);
    uint32_t crtc_id = (uint32_t)connector.value[PROP_CRTC_ID];
    char mode[192] = "none";
    if (crtc_id) {
        props_read(c->kms->fd, crtc_id, DRM_MODE_OBJECT_CRTC, &crtc);
        struct drm_blob *blob = crtc.value[PROP_MODE_ID] ?
            drm_blob_get(c->kms->fd, (uint32_t)crtc.value[PROP_MODE_ID]) : NULL;
        if (blob && blob->length >= sizeof(drm_mode_info)) mode_text(mode, sizeof(mode), blob->data);
        drm_blob_free(blob);
    }
    tomoe_log(LOG_INFO, "tomoe: kms %s %s: %s, EDID blob %llu, link-status %s, CRTC_ID %u, "
        "ACTIVE %llu, VRR_ENABLED %llu, GAMMA_LUT %llu, DEGAMMA_LUT %llu, CTM %llu, mode %s",
        c->screen.name, label, connection, (unsigned long long)connector.value[PROP_EDID],
        link_status(&connector), crtc_id, (unsigned long long)crtc.value[PROP_ACTIVE],
        (unsigned long long)crtc.value[PROP_VRR_ENABLED],
        (unsigned long long)crtc.value[PROP_GAMMA_LUT],
        (unsigned long long)crtc.value[PROP_DEGAMMA_LUT], (unsigned long long)crtc.value[PROP_CTM],
        mode);
}

static bool plane_zpos(const struct plane *plane, size_t index, int64_t *zpos) {
    static bool read;
    static bool synthetic;
    static int stride;
    if (!read) {
        const char *text = tomoe_test_flag_value("zpos-stride");
        char *end = NULL;
        long parsed = text && *text ? strtol(text, &end, 10) : 0;
        synthetic = text && *text && end && !*end;
        stride = (int)parsed;
        read = true;
    }
    if (plane->props.id[PROP_ZPOS] && !plane->zpos_mutable) {
        *zpos = (int64_t)plane->props.value[PROP_ZPOS];
        return true;
    }
    if (!synthetic) return false;
    *zpos = (int64_t)stride * (int64_t)index;
    return true;
}

static bool atomic_try(struct kms *kms, struct screen_update *updates, size_t count, bool test,
        bool wake, bool async, bool *woke) {
    if (count > kms->plans_capacity) {
        size_t capacity = count * 2 > 4 ? count * 2 : 4;
        struct plan *grown = realloc(kms->plans, capacity * sizeof(*grown));
        if (!grown) {
            kms->last_ret = -ENOMEM;
            return false;
        }
        kms->plans = grown;
        kms->plans_capacity = capacity;
    }
    struct plan *plans = kms->plans;
    if (count) memset(plans, 0, count * sizeof(*plans));
    bool shared = !kms->req_busy;
    struct drm_atomic local;
    struct drm_atomic *req;
    if (shared) {
        drm_atomic_reset(&kms->req);
        req = &kms->req;
        kms->req_busy = true;
    } else {
        drm_atomic_init(&local);
        req = &local;
    }
    char *text = NULL;
    size_t text_size = 0;
    trace = log_verbosity >= LOG_INFO ? open_memstream(&text, &text_size) : NULL;
    bool ok = plans != NULL, modeset = false, flip = false, tearing = false;
    uint64_t claimed = 0;
    for (size_t i = 0; i < count; i++) {
        plans[i].fence = -1;
        for (size_t k = 0; k < SCREEN_OVERLAYS; k++) plans[i].overlay_fence[k] = -1;
    }
    for (size_t i = 0; ok && i < count; i++) {
        struct connector *c = wl_container_of(updates[i].output, c, screen);
        const struct screen_state *state = &updates[i].base;
        struct plan *p = &plans[i];
        p->enable = enabled_after(c, state);
        if (!p->enable) {
            if (!c->crtc) continue;
            p->crtc = c->crtc;
            modeset = true;
            if (trace) fprintf(trace, "\n  %s off, crtc %u:", c->screen.name, c->crtc->id);
            add(req, c->id, &c->props, PROP_CRTC_ID, 0);
            add(req, c->crtc->id, &c->crtc->props, PROP_ACTIVE, 0);
            add(req, c->crtc->id, &c->crtc->props, PROP_MODE_ID, 0);
            plane_set(req, c->crtc->primary, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
            if (c->crtc->cursor) plane_set(req, c->crtc->cursor, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
            for (size_t k = 0; k < c->crtc->overlay_count; k++)
                plane_set(req, c->crtc->overlay[k], 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
            continue;
        }
        p->crtc = pick_crtc_excluding(c, claimed);
        ok = p->crtc && mode_for(c, state, &p->mode);
        if (!ok) break;
        size_t crtc_idx = (size_t)(p->crtc - kms->crtcs);
        if (crtc_idx < 64) claimed |= 1ULL << crtc_idx;
        struct buffer *buffer = (state->committed & SCREEN_BUFFER) ? state->buffer : c->queued ?
            c->queued : c->current;
        p->fb = buffer ? fb_for(kms, buffer) : 0;
        ok = p->fb != 0;
        if (!ok) break;
        if (wake) {
            const drm_mode_info *light = NULL;
            if (c->waking && !c->wake_due && p->crtc->active &&
                    p->crtc->mode.hdisplay <= buffer->width && p->crtc->mode.vdisplay <= buffer->height)
                light = &p->crtc->mode;
            else if (!c->waking && c->dark && kms->wake_ms && c->wake_timer &&
                    memcmp(&c->wake_light, &p->mode, sizeof(p->mode)) &&
                    c->wake_light.hdisplay <= buffer->width &&
                    c->wake_light.vdisplay <= buffer->height)
                light = &c->wake_light;
            if (light) {
                p->wake = *woke = true;
                p->target = p->mode;
                p->mode = *light;
            }
        }
        p->modeset = c->relight || !p->crtc->active || p->crtc->owner != c ||
            memcmp(&p->mode, &p->crtc->mode, sizeof(p->mode));
        modeset |= p->modeset;
        flip |= (state->committed & SCREEN_BUFFER) != 0;
        p->async = async && state->tearing_page_flip && !state->overlay_count;
        tearing |= p->async;
        if (trace) {
            char mode[192];
            mode_text(mode, sizeof(mode), &p->mode);
            fprintf(trace, "\n  %s %s, crtc %u, mode %s, fb %u from a %dx%d buffer", c->screen.name,
                p->modeset ? "modeset" : "flip", p->crtc->id, mode, p->fb, buffer->width,
                buffer->height);
            if (p->wake) {
                mode_text(mode, sizeof(mode), &p->target);
                fprintf(trace, " cropped, lighting the sink before %s", mode);
            }
            fputc(':', trace);
        }
        if (p->modeset) {
            ok = drm_blob_create(kms->fd, &p->mode, sizeof(p->mode), &p->mode_blob);
            if (!ok) break;
            add(req, c->id, &c->props, PROP_CRTC_ID, p->crtc->id);
            add(req, p->crtc->id, &p->crtc->props, PROP_MODE_ID, p->mode_blob);
            add(req, p->crtc->id, &p->crtc->props, PROP_ACTIVE, 1);
            add(req, c->id, &c->props, PROP_LINK_STATUS, DRM_MODE_LINK_STATUS_GOOD);
        }
        p->fence = sync_file(state);
        size_t slots = p->crtc->overlay_count < SCREEN_OVERLAYS ? p->crtc->overlay_count :
            SCREEN_OVERLAYS;
        size_t active_idx[SCREEN_OVERLAYS];
        size_t under_idx[SCREEN_OVERLAYS], over_idx[SCREEN_OVERLAYS];
        size_t under_count = 0, over_count = 0;
        if (!p->async) {
            for (size_t k = 0; k < state->overlay_count && k < SCREEN_OVERLAYS; k++) {
                if (!state->overlays[k].buffer) continue;
                if (state->overlays[k].underlay) under_idx[under_count++] = k;
                else over_idx[over_count++] = k;
            }
        }
        c->screen.underlay_plan = 0;
        if (test && (under_count || over_count)) c->screen.plane_tests++;
        int pri_src_w = (p->wake ? (int)p->mode.hdisplay : buffer->width) << 16;
        int pri_src_h = (p->wake ? (int)p->mode.vdisplay : buffer->height) << 16;
        struct output *out = !p->async ? output_for_screen(kms->server, &c->screen) : NULL;
        uint64_t pz = 0;
        if (p->async || under_count + over_count == 0) {
            plane_set(req, p->crtc->primary, p->crtc->id, p->fb, 0, 0, p->mode.hdisplay,
                p->mode.vdisplay, 0, 0, pri_src_w, pri_src_h);
            if (p->crtc->primary->zpos_mutable)
                add(req, p->crtc->primary->id, &p->crtc->primary->props, PROP_ZPOS,
                    p->crtc->primary->zpos_min);
            if (p->fence >= 0)
                add(req, p->crtc->primary->id, &p->crtc->primary->props, PROP_IN_FENCE_FD,
                    (uint64_t)p->fence);
            if (!p->async)
                for (size_t k = 0; k < slots; k++)
                    plane_set(req, p->crtc->overlay[k], 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        } else if (!under_count) {
            if (over_count > slots) ok = false;
            uint64_t base_z = p->crtc->primary->zpos_mutable ? p->crtc->primary->zpos_min :
                p->crtc->primary->props.value[PROP_ZPOS];
            plane_set(req, p->crtc->primary, p->crtc->id, p->fb, 0, 0, p->mode.hdisplay,
                p->mode.vdisplay, 0, 0, pri_src_w, pri_src_h);
            if (p->crtc->primary->zpos_mutable)
                add(req, p->crtc->primary->id, &p->crtc->primary->props, PROP_ZPOS, base_z);
            if (p->fence >= 0)
                add(req, p->crtc->primary->id, &p->crtc->primary->props, PROP_IN_FENCE_FD,
                    (uint64_t)p->fence);
            for (size_t k = 0; ok && k < slots; k++) {
                struct plane *ovl = p->crtc->overlay[k];
                if (k >= over_count) {
                    plane_set(req, ovl, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
                    continue;
                }
                size_t idx = over_idx[k];
                const struct screen_overlay *overlay = &state->overlays[idx];
                uint32_t ofb = fb_for(kms, overlay->buffer);
                if (!ofb) { ok = false; break; }
                struct box dst = { overlay->x, overlay->y, overlay->width, overlay->height };
                struct box live;
                if (out && planes_geometry(out, idx, &live)) dst = live;
                plane_set(req, ovl, p->crtc->id, ofb, dst.x, dst.y, dst.width, dst.height,
                    overlay->src_x, overlay->src_y, overlay->src_width, overlay->src_height);
                if (ovl->zpos_mutable) {
                    uint64_t z = (p->crtc->primary->props.id[PROP_ZPOS] ? base_z + 1 + k :
                        ovl->zpos_min + k);
                    if (z < ovl->zpos_min) z = ovl->zpos_min;
                    if (z > ovl->zpos_max) z = ovl->zpos_max;
                    add(req, ovl->id, &ovl->props, PROP_ZPOS, z);
                }
                if (overlay->wait) {
                    p->overlay_fence[idx] = timeline_export_sync_file(overlay->wait,
                        overlay->wait_point);
                    if (p->overlay_fence[idx] >= 0)
                        add(req, ovl->id, &ovl->props, PROP_IN_FENCE_FD,
                            (uint64_t)p->overlay_fence[idx]);
                }
            }
        } else if (zpos_underlay_plan(p->crtc, slots, under_count, over_count, &pz)) {
            plane_set(req, p->crtc->primary, p->crtc->id, p->fb, 0, 0, p->mode.hdisplay,
                p->mode.vdisplay, 0, 0, pri_src_w, pri_src_h);
            if (p->crtc->primary->zpos_mutable)
                add(req, p->crtc->primary->id, &p->crtc->primary->props, PROP_ZPOS, pz);
            if (p->fence >= 0)
                add(req, p->crtc->primary->id, &p->crtc->primary->props, PROP_IN_FENCE_FD,
                    (uint64_t)p->fence);
            size_t u = 0, v = 0;
            for (size_t k = 0; ok && k < slots; k++) {
                struct plane *ovl = p->crtc->overlay[k];
                bool take_under = u < under_count && ovl->zpos_mutable &&
                    ovl->zpos_min + u < pz && ovl->zpos_min + u <= ovl->zpos_max;
                bool take_over = !take_under && v < over_count &&
                    (!ovl->props.id[PROP_ZPOS] ||
                        (ovl->zpos_mutable ? ovl->zpos_max > pz :
                            ovl->props.value[PROP_ZPOS] > pz));
                if (!take_under && !take_over) {
                    plane_set(req, ovl, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
                    continue;
                }
                size_t idx = take_under ? under_idx[u] : over_idx[v];
                const struct screen_overlay *overlay = &state->overlays[idx];
                uint32_t ofb = fb_for(kms, overlay->buffer);
                if (!ofb) { ok = false; break; }
                struct box dst = { overlay->x, overlay->y, overlay->width, overlay->height };
                struct box live;
                if (out && planes_geometry(out, idx, &live)) dst = live;
                plane_set(req, ovl, p->crtc->id, ofb, dst.x, dst.y, dst.width, dst.height,
                    overlay->src_x, overlay->src_y, overlay->src_width, overlay->src_height);
                if (ovl->zpos_mutable) {
                    uint64_t z = take_under ? ovl->zpos_min + u : pz + 1 + v;
                    if (z < ovl->zpos_min) z = ovl->zpos_min;
                    if (z > ovl->zpos_max) z = ovl->zpos_max;
                    add(req, ovl->id, &ovl->props, PROP_ZPOS, z);
                }
                if (overlay->wait) {
                    p->overlay_fence[idx] = timeline_export_sync_file(overlay->wait,
                        overlay->wait_point);
                    if (p->overlay_fence[idx] >= 0)
                        add(req, ovl->id, &ovl->props, PROP_IN_FENCE_FD,
                            (uint64_t)p->overlay_fence[idx]);
                }
                if (take_under) u++;
                else v++;
            }
            if (u < under_count || v < over_count) ok = false;
            else if (under_count) c->screen.underlay_plan = 1;
        } else if (!p->wake && under_count + over_count <= slots) {
            struct plane *pipe[SCREEN_OVERLAYS + 1];
            pipe[0] = p->crtc->primary;
            for (size_t k = 0; k < slots; k++) pipe[k + 1] = p->crtc->overlay[k];
            size_t total = under_count + 1 + over_count;
            int64_t prev_z = 0;
            bool have_z = false;
            for (size_t s_idx = 0; ok && s_idx < total; s_idx++) {
                int64_t z;
                if (!plane_zpos(pipe[s_idx], s_idx, &z)) continue;
                if (have_z && z < prev_z) ok = false;
                prev_z = z;
                have_z = true;
            }
            for (size_t u = 0; u < under_count; u++) active_idx[u] = under_idx[u];
            for (size_t v = 0; v < over_count; v++) active_idx[under_count + v] = over_idx[v];
            for (size_t s_idx = 0; ok && s_idx <= slots; s_idx++) {
                struct plane *pl = pipe[s_idx];
                if (s_idx >= total) {
                    plane_set(req, pl, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
                    continue;
                }
                if (s_idx == under_count) {
                    plane_set(req, pl, p->crtc->id, p->fb, 0, 0, p->mode.hdisplay,
                        p->mode.vdisplay, 0, 0, pri_src_w, pri_src_h);
                    if (pl->zpos_mutable) {
                        uint64_t z = pl->zpos_min + s_idx;
                        if (z > pl->zpos_max) z = pl->zpos_max;
                        add(req, pl->id, &pl->props, PROP_ZPOS, z);
                    }
                    if (p->fence >= 0)
                        add(req, pl->id, &pl->props, PROP_IN_FENCE_FD, (uint64_t)p->fence);
                    continue;
                }
                size_t a = s_idx < under_count ? s_idx : s_idx - 1;
                size_t idx = active_idx[a];
                const struct screen_overlay *overlay = &state->overlays[idx];
                uint32_t ofb = fb_for(kms, overlay->buffer);
                if (!ofb) { ok = false; break; }
                struct box dst = { overlay->x, overlay->y, overlay->width, overlay->height };
                struct box live;
                if (out && planes_geometry(out, idx, &live)) dst = live;
                plane_set(req, pl, p->crtc->id, ofb, dst.x, dst.y, dst.width, dst.height,
                    overlay->src_x, overlay->src_y, overlay->src_width, overlay->src_height);
                if (pl->zpos_mutable) {
                    uint64_t z = pl->zpos_min + s_idx;
                    if (z > pl->zpos_max) z = pl->zpos_max;
                    add(req, pl->id, &pl->props, PROP_ZPOS, z);
                }
                if (overlay->wait) {
                    p->overlay_fence[idx] = timeline_export_sync_file(overlay->wait,
                        overlay->wait_point);
                    if (p->overlay_fence[idx] >= 0)
                        add(req, pl->id, &pl->props, PROP_IN_FENCE_FD,
                            (uint64_t)p->overlay_fence[idx]);
                }
            }
            if (ok && under_count) c->screen.underlay_plan = 2;
        } else {
            ok = false;
        }
        if (state->committed & SCREEN_VRR)
            add(req, p->crtc->id, &p->crtc->props, PROP_VRR_ENABLED,
                state->adaptive_sync_enabled && c->screen.adaptive_sync_supported);
        p->gamma = (state->committed & SCREEN_GAMMA) != 0;
        if (p->gamma) {
            p->gamma_blob = gamma_blob(kms, state);
            add(req, p->crtc->id, &p->crtc->props, PROP_GAMMA_LUT, p->gamma_blob);
        }
        p->profile = (state->committed & SCREEN_PROFILE) &&
            (state->profile || p->crtc->degamma_blob || p->crtc->ctm_blob);
        if (p->profile && state->profile) {
            const struct profile *profile = state->profile;
            p->degamma_blob = lut_blob(kms, profile->degamma, profile->degamma, profile->degamma,
                profile->degamma_size);
            p->ctm_blob = ctm_blob(kms, profile);
            ok = ok && p->degamma_blob && p->ctm_blob;
        }
        if (p->profile) {
            add(req, p->crtc->id, &p->crtc->props, PROP_DEGAMMA_LUT, p->degamma_blob);
            add(req, p->crtc->id, &p->crtc->props, PROP_CTM, p->ctm_blob);
        }
        if (p->crtc->cursor && !p->async) cursor_plane_set(req, c, p->crtc);
    }
    uint32_t flags = test ? DRM_MODE_ATOMIC_TEST_ONLY : DRM_MODE_ATOMIC_NONBLOCK;
    if (modeset) flags |= DRM_MODE_ATOMIC_ALLOW_MODESET;
    if (!test && flip) flags |= DRM_MODE_PAGE_FLIP_EVENT;
    if (tearing && !modeset) {
        ok = ok && kms->async_atomic;
        flags |= DRM_MODE_PAGE_FLIP_ASYNC;
    }
    if (modeset && !test) flags &= ~DRM_MODE_ATOMIC_NONBLOCK;
    int ret = ok ? drm_atomic_commit(kms->fd, req, flags, kms) : 0;
    kms->last_ret = ok ? ret : -EINVAL;
    ok = ok && ret == 0;
    if (ret == -EBUSY && !test) {
        for (size_t i = 0; i < count; i++) {
            struct connector *c = wl_container_of(updates[i].output, c, screen);
            c->screen.deferrals++;
            if ((updates[i].base.committed & SCREEN_BUFFER) &&
                    (c->flip_pending || c->cursor_inflight)) {
                c->screen.deferred = true;
                c->redraw = true;
            }
        }
    }
    if (trace) {
        fclose(trace);
        trace = NULL;
        if (text && modeset && (!test || !ok))
            tomoe_log(LOG_INFO, "tomoe: kms %s commit, flags 0x%x:%s\n  %s", test ? "test" : "real",
                flags, text, ok ? "accepted" : ret ? strerror(-ret) : "not submitted");
        free(text);
    }
    for (size_t i = 0; plans && i < count; i++) {
        struct plan *p = &plans[i];
        if (p->fence >= 0) close(p->fence);
        for (size_t k = 0; k < SCREEN_OVERLAYS; k++)
            if (p->overlay_fence[k] >= 0) close(p->overlay_fence[k]);
        struct connector *c = wl_container_of(updates[i].output, c, screen);
        const struct screen_state *state = &updates[i].base;
        if (!ok || test) {
            if (p->mode_blob) drm_blob_destroy(kms->fd, p->mode_blob);
            if (p->gamma_blob) drm_blob_destroy(kms->fd, p->gamma_blob);
            if (p->degamma_blob) drm_blob_destroy(kms->fd, p->degamma_blob);
            if (p->ctm_blob) drm_blob_destroy(kms->fd, p->ctm_blob);
            continue;
        }
        overlay_commit(c, state);
        if (!p->enable) {
            if (p->crtc) {
                if (p->crtc->mode_blob) drm_blob_destroy(kms->fd, p->crtc->mode_blob);
                p->crtc->mode_blob = 0;
                p->crtc->active = false;
                p->crtc->owner = NULL;
            }
            c->crtc = NULL;
            buffer_unlock(c->queued);
            buffer_unlock(c->current);
            c->queued = c->current = NULL;
            c->flip_pending = false;
            flip_disarmed(c);
            c->waking = c->wake_due = c->relight = false;
            wake_arm(c, 0);
            c->cursor_dirty = c->cursor_inflight = c->redraw = false;
            ns_timer_arm(&c->cursor_timer, 0);
            cursor_settle(c, true);
            overlay_promote(c);
            continue;
        }
        c->crtc = p->crtc;
        p->crtc->owner = c;
        p->crtc->active = true;
        c->relight = c->dark = false;
        if (p->modeset) {
            if (p->crtc->mode_blob) drm_blob_destroy(kms->fd, p->crtc->mode_blob);
            p->crtc->mode_blob = p->mode_blob;
            p->crtc->mode = p->mode;
        }
        if (p->wake && !c->waking) {
            char lit[192], target[192];
            mode_text(lit, sizeof(lit), &p->mode);
            mode_text(target, sizeof(target), &p->target);
            tomoe_log(LOG_INFO, "tomoe: kms %s was dark; lit at its preferred %s first, %s in %u ms",
                c->screen.name, lit, target, kms->wake_ms);
            c->wake_due = false;
            wake_arm(c, kms->wake_ms);
        } else if (!p->wake && c->waking) {
            c->wake_due = false;
            wake_arm(c, 0);
        }
        c->waking = p->wake;
        if (p->wake) c->wake_target = p->target;
        if (p->gamma) {
            if (p->crtc->gamma_blob) drm_blob_destroy(kms->fd, p->crtc->gamma_blob);
            p->crtc->gamma_blob = p->gamma_blob;
        }
        if (p->profile) {
            if (p->crtc->degamma_blob) drm_blob_destroy(kms->fd, p->crtc->degamma_blob);
            if (p->crtc->ctm_blob) drm_blob_destroy(kms->fd, p->crtc->ctm_blob);
            p->crtc->degamma_blob = p->degamma_blob;
            p->crtc->ctm_blob = p->ctm_blob;
        }
        if (state->committed & SCREEN_BUFFER) {
            buffer_unlock(c->queued);
            c->queued = buffer_lock(state->buffer);
            c->flip_pending = true;
            c->flip_seq = c->screen.commit_seq + 1;
            flip_armed(c);
        }
        c->flip_async = p->async;
        if (p->async) continue;
        c->cursor_dirty = c->cursor_inflight = false;
        ns_timer_arm(&c->cursor_timer, 0);
        if (!p->crtc->cursor) continue;
        cursor_submitted(c, true);
        if (!(state->committed & SCREEN_BUFFER)) cursor_completed(c, true, 0);
    }
    for (size_t i = 0; ok && !test && modeset && log_verbosity >= LOG_INFO && i < count; i++) {
        struct connector *c = wl_container_of(updates[i].output, c, screen);
        if (plans[i].modeset || (!plans[i].enable && plans[i].crtc)) log_kernel_state(c, "kernel state");
    }
    if (shared) kms->req_busy = false;
    else drm_atomic_finish(&local);
    return ok;
}

static bool atomic_commit(struct kms *kms, struct screen_update *updates, size_t count, bool test) {
    if (!test) {
        drain_flips(kms, updates, count);
        probe_dark(updates, count);
    }
    bool woke = false;
    bool ok = atomic_try(kms, updates, count, test, !test, true, &woke);
    for (size_t i = 0; !ok && !test && kms->last_ret != -EBUSY && i < count; i++) {
        struct connector *c = wl_container_of(updates[i].output, c, screen);
        if (!updates[i].base.tearing_page_flip) continue;
        if (!c->async_refused)
            tomoe_log(LOG_ERROR, "tomoe: kms %s refused an async page flip (%s); presenting at the "
                "vblank instead", c->screen.name, strerror(-kms->last_ret));
        c->async_refused = true;
        if (!(updates[i].base.committed & ~(SCREEN_BUFFER | SCREEN_WAIT))) c->screen.tearing = false;
        ok = atomic_try(kms, updates, count, test, !test, false, &woke);
        break;
    }
    if (ok || !woke) return ok;
    tomoe_log(LOG_INFO, "tomoe: kms lighting a dark sink at its preferred mode first failed; "
        "setting the requested mode directly");
    return atomic_try(kms, updates, count, test, false, false, &woke);
}

static void wait_fence(int fd) {
    if (fd < 0) return;
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    poll(&pfd, 1, 1000);
    close(fd);
}

static void present(struct connector *c, unsigned seq, unsigned sec, unsigned usec);

static void legacy_modeset_done(void *data) {
    struct connector *c = data;
    if (!c->present_pending) return;
    c->present_pending = false;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    present(c, 0, (unsigned)now.tv_sec, (unsigned)(now.tv_nsec / 1000));
    screen_send_frame(&c->screen);
}

static bool legacy_commit(struct kms *kms, struct screen_update *updates, size_t count, bool test) {
    if (!test) drain_flips(kms, updates, count);
    for (size_t i = 0; i < count; i++) {
        struct connector *c = wl_container_of(updates[i].output, c, screen);
        const struct screen_state *state = &updates[i].base;
        if (!enabled_after(c, state)) {
            if (test || !c->crtc) continue;
            drm_set_crtc(kms->fd, c->crtc->id, 0, 0, 0, NULL, 0, NULL);
            c->crtc->active = false;
            c->crtc->owner = NULL;
            c->crtc = NULL;
            buffer_unlock(c->queued);
            buffer_unlock(c->current);
            c->queued = c->current = NULL;
            continue;
        }
        struct crtc *crtc = pick_crtc(c);
        drm_mode_info mode;
        if (!crtc || !mode_for(c, state, &mode)) return false;
        struct buffer *buffer = (state->committed & SCREEN_BUFFER) ? state->buffer : c->current;
        uint32_t fb = buffer ? fb_for(kms, buffer) : 0;
        if (!fb || state->tearing_page_flip) return false;
        if (test) continue;
        wait_fence(sync_file(state));
        bool modeset = !crtc->active || crtc->owner != c || memcmp(&mode, &crtc->mode, sizeof(mode));
        if (modeset) {
            if (!drm_set_crtc(kms->fd, crtc->id, fb, 0, 0, &c->id, 1, &mode)) return false;
            crtc->mode = mode;
            crtc->active = true;
            crtc->owner = c;
            c->crtc = crtc;
            buffer_unlock(c->current);
            c->current = buffer_lock(buffer);
            c->present_pending = true;
            c->flip_seq = c->screen.commit_seq + 1;
            wl_event_loop_add_idle(wl_display_get_event_loop(kms->server->display),
                legacy_modeset_done, c);
        } else if (state->committed & SCREEN_BUFFER) {
            if (!drm_page_flip(kms->fd, crtc->id, fb, DRM_MODE_PAGE_FLIP_EVENT, kms)) return false;
            buffer_unlock(c->queued);
            c->queued = buffer_lock(buffer);
            c->flip_pending = true;
            c->flip_seq = c->screen.commit_seq + 1;
        }
        if ((state->committed & SCREEN_GAMMA) && state->gamma)
            drm_crtc_set_gamma(kms->fd, crtc->id, (uint32_t)state->gamma_size, state->gamma,
                state->gamma + state->gamma_size, state->gamma + state->gamma_size * 2);
    }
    return true;
}

static bool commit(struct screen_update *updates, size_t count, bool test) {
    struct connector *first = wl_container_of(updates[0].output, first, screen);
    struct kms *kms = first->kms;
    if (!session_active(kms->server)) return test ? false : true;
    return kms->atomic ? atomic_commit(kms, updates, count, test) :
        legacy_commit(kms, updates, count, test);
}

static bool connector_test(struct screen_update *updates, size_t count) {
    return commit(updates, count, true);
}

static bool connector_commit(struct screen_update *updates, size_t count) {
    return commit(updates, count, false);
}

static size_t connector_overlays(struct screen *screen) {
    struct connector *c = wl_container_of(screen, c, screen);
    struct crtc *crtc = pick_crtc(c);
    return crtc && c->kms->atomic ? crtc->overlay_count : 0;
}

static const struct format_set *connector_formats(struct screen *screen) {
    struct connector *c = wl_container_of(screen, c, screen);
    struct crtc *crtc = pick_crtc(c);
    return crtc && crtc->primary ? &crtc->primary->formats : NULL;
}

static const struct format_set *connector_overlay_formats(struct screen *screen) {
    struct connector *c = wl_container_of(screen, c, screen);
    struct crtc *crtc = pick_crtc(c);
    return crtc && c->kms->atomic && crtc->overlay_count ? &crtc->overlay[0]->formats : NULL;
}

static dev_t connector_device(struct screen *screen) {
    struct connector *c = wl_container_of(screen, c, screen);
    return c->kms->devnum;
}

static size_t connector_gamma_size(struct screen *screen) {
    struct connector *c = wl_container_of(screen, c, screen);
    struct crtc *crtc = pick_crtc(c);
    return crtc ? crtc->gamma_size : 0;
}

static size_t connector_degamma_size(struct screen *screen) {
    struct connector *c = wl_container_of(screen, c, screen);
    struct crtc *crtc = pick_crtc(c);
    return crtc ? crtc->degamma_size : 0;
}

static void cursor_free(struct connector *c, int i) {
    struct dumb *bo = &c->cursor_bo[i];
    if (c->cursor_fb[i]) drm_fb_remove(c->kms->fd, c->cursor_fb[i]);
    if (bo->map) munmap(bo->map, bo->size);
    if (bo->handle) drm_dumb_destroy(c->kms->fd, bo->handle);
    c->cursor_fb[i] = 0;
    *bo = (struct dumb){0};
}

static bool cursor_slot_busy(const struct connector *c, int slot) {
    if (slot == c->cursor_shown) return true;
    for (int i = 0; i < c->cursor_pending_count; i++)
        if (c->cursor_pending[i].slot == slot) return true;
    return false;
}

static void cursor_retire(struct connector *c, int slot, int64_t now) {
    if (slot < 0 || cursor_slot_busy(c, slot)) return;
    int64_t hold = c->screen.refresh > 0 ? 1250000000000LL / c->screen.refresh : 25000000;
    c->cursor_retire_at[slot] = now + hold;
}

static void cursor_submitted(struct connector *c, bool flip) {
    if (c->cursor_pending_count == CURSOR_PENDING) cursor_settle(c, false);
    c->cursor_pending[c->cursor_pending_count++] = (struct cursor_commit){ .seq = ++c->cursor_seq,
        .input_oldest = c->cursor_input_oldest, .input_newest = c->cursor_input_newest,
        .slot = cursor_visible(c) ? c->cursor_front : -1, .flip = flip };
    c->cursor_input_oldest = c->cursor_input_newest = 0;
}

static void cursor_reupload(struct connector *c);

static void cursor_completed(struct connector *c, bool flip, int64_t when) {
    int i = 0;
    while (i < c->cursor_pending_count && c->cursor_pending[i].flip != flip) i++;
    if (i == c->cursor_pending_count) return;
    struct cursor_commit done = c->cursor_pending[i];
    if (when && done.input_newest && when > done.input_newest) {
        timing_add(TIMING_CURSOR_NEWEST, (uint64_t)(when - done.input_newest));
        timing_add(TIMING_CURSOR_OLDEST, (uint64_t)(when - done.input_oldest));
    }
    memmove(&c->cursor_pending[i], &c->cursor_pending[i + 1],
        (size_t)(c->cursor_pending_count - i - 1) * sizeof(done));
    c->cursor_pending_count--;
    int64_t now = monotonic_ns();
    if (done.seq > c->cursor_shown_seq) {
        int replaced = c->cursor_shown;
        c->cursor_shown = done.slot;
        c->cursor_shown_seq = done.seq;
        if (replaced != done.slot) cursor_retire(c, replaced, now);
    } else {
        cursor_retire(c, done.slot, now);
    }
    if (c->cursor_upload_pending) cursor_reupload(c);
}

static void cursor_settle(struct connector *c, bool off) {
    while (c->cursor_pending_count) cursor_completed(c, c->cursor_pending[0].flip, 0);
    if (!off) return;
    int shown = c->cursor_shown;
    c->cursor_shown = -1;
    cursor_retire(c, shown, monotonic_ns());
}

static int cursor_slot(struct connector *c, int64_t now, int64_t *ready) {
    int best = -1;
    *ready = 0;
    for (int s = 0; s < CURSOR_SLOTS; s++) {
        if (cursor_slot_busy(c, s)) continue;
        if (now < c->cursor_retire_at[s]) {
            if (!*ready || c->cursor_retire_at[s] < *ready) *ready = c->cursor_retire_at[s];
            continue;
        }
        if (s == c->cursor_front) return s;
        if (best < 0 || c->cursor_retire_at[s] < c->cursor_retire_at[best]) best = s;
    }
    return best;
}

static bool cursor_upload(struct connector *c, struct buffer *buffer) {
    struct kms *kms = c->kms;
    void *data;
    uint32_t format;
    size_t stride;
    if (buffer->width > (int)kms->cursor_width || buffer->height > (int)kms->cursor_height) return false;
    int64_t now = monotonic_ns(), ready;
    int slot = cursor_slot(c, now, &ready);
    if (slot < 0) {
        c->cursor_upload_pending = true;
        if (ready && (!c->cursor_timer.at || ready < c->cursor_timer.at))
            ns_timer_arm(&c->cursor_timer, ready);
        return true;
    }
    if (!buffer_begin_access(buffer, BUFFER_READ, &data, &format, &stride)) return false;
    bool ok = format == DRM_FORMAT_ARGB8888 && stride >= (size_t)buffer->width * 4;
    struct dumb *bo = &c->cursor_bo[slot];
    if (ok && !bo->map) {
        uint64_t offset = 0;
        void *map = MAP_FAILED;
        ok = drm_dumb_create(kms->fd, (uint32_t)kms->cursor_width,
                (uint32_t)kms->cursor_height, 32, &bo->handle, &bo->pitch, &bo->size) &&
            drm_dumb_map(kms->fd, bo->handle, &offset) &&
            (map = mmap(NULL, bo->size, PROT_READ | PROT_WRITE, MAP_SHARED, kms->fd,
                (off_t)offset)) != MAP_FAILED &&
            drm_fb_add(kms->fd, (uint32_t)kms->cursor_width, (uint32_t)kms->cursor_height,
                DRM_FORMAT_ARGB8888, (uint32_t[4]){ bo->handle }, (uint32_t[4]){ bo->pitch },
                (uint32_t[4]){ 0 }, NULL, &c->cursor_fb[slot], false);
        bo->map = map == MAP_FAILED ? NULL : map;
        if (!ok) cursor_free(c, slot);
    }
    if (ok) {
        memset(bo->map, 0, bo->size);
        for (int y = 0; y < buffer->height; y++)
            memcpy(bo->map + (size_t)y * bo->pitch, (uint8_t *)data + (size_t)y * stride,
                (size_t)buffer->width * 4);
    }
    buffer_end_access(buffer);
    if (ok) {
        c->cursor_front = slot;
        c->cursor_upload_pending = false;
    }
    return ok;
}

static bool cursor_put(struct connector *c) {
    if (c->kms->atomic) {
        cursor_queue(c);
        return true;
    }
    bool ok = c->cursor_on ? drm_set_cursor2(c->kms->fd, c->crtc->id,
            c->cursor_bo[c->cursor_front].handle, (uint32_t)c->kms->cursor_width,
            (uint32_t)c->kms->cursor_height, c->cursor_hot_x, c->cursor_hot_y) :
        drm_set_cursor(c->kms->fd, c->crtc->id, 0, 0, 0);
    if (ok) {
        cursor_submitted(c, false);
        cursor_completed(c, false, 0);
    }
    return ok;
}

static void cursor_reupload(struct connector *c) {
    struct buffer *buffer = c->kms->server->cursor_image.buffer;
    if (!c->cursor_on || !buffer || !c->crtc || !cursor_upload(c, buffer)) {
        c->cursor_upload_pending = false;
        return;
    }
    if (!c->cursor_upload_pending) cursor_put(c);
}

static bool connector_cursor(struct screen *screen, struct buffer *buffer, int hotspot_x,
        int hotspot_y) {
    struct connector *c = wl_container_of(screen, c, screen);
    if (!c->crtc || (c->kms->atomic && !c->crtc->cursor)) return false;
    c->cursor_hot_x = hotspot_x;
    c->cursor_hot_y = hotspot_y;
    if (!buffer) {
        c->cursor_on = c->cursor_upload_pending = false;
        cursor_put(c);
        return true;
    }
    if (!cursor_upload(c, buffer)) return false;
    c->cursor_on = true;
    return c->cursor_upload_pending || cursor_put(c);
}

static bool compose_carries_cursor(const struct connector *c) {
    return c->screen.needs_frame && !c->screen.tearing && !c->flip_async;
}

static bool cursor_early(void) {
    static int early = -1;
    if (early < 0) early = tomoe_test_flag("cursor-early");
    return early;
}

static bool cursor_blocked(const struct connector *c) {
    bool early = cursor_early();
    return !c->crtc || !c->crtc->cursor || (c->flip_pending && !early) || c->cursor_inflight ||
        (compose_carries_cursor(c) && !early);
}

static int64_t cursor_lead(const struct connector *c) {
    int64_t lead = c->screen.refresh > 0 ? 250000000000LL / c->screen.refresh : 0;
    return lead > CURSOR_LEAD_NS ? CURSOR_LEAD_NS : lead;
}

static int64_t cursor_period(const struct connector *c) {
    return c->screen.refresh > 0 ? 1000000000000LL / c->screen.refresh : 16000000;
}

static void cursor_commit(struct connector *c) {
    struct kms *kms = c->kms;
    if (!c->cursor_dirty || !c->crtc->active) return;
    if (cursor_blocked(c) || !session_active(kms->server)) {
        cursor_retry(c);
        return;
    }
    input_latch(kms->server);
    if (cursor_blocked(c)) {
        cursor_retry(c);
        return;
    }
    struct drm_atomic request;
    drm_atomic_init(&request);
    cursor_plane_set(&request, c, c->crtc);
    int ret = drm_atomic_commit(kms->fd, &request,
        DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT, CURSOR_EVENT(kms));
    drm_atomic_finish(&request);
    if (ret == 0) {
        c->cursor_inflight = true;
        c->cursor_dirty = false;
        ns_timer_arm(&c->cursor_timer, 0);
        cursor_submitted(c, false);
    } else if (ret == -EBUSY) {
        c->screen.deferrals++;
        if (c->flip_pending) return;
        int64_t now = monotonic_ns(), vblank = screen_next_vblank(&c->screen, now + cursor_lead(c));
        ns_timer_arm(&c->cursor_timer, vblank ? vblank - cursor_lead(c) : now + CURSOR_LEAD_NS);
    } else {
        screen_schedule_frame(&c->screen);
    }
}

static void cursor_fire(void *data) {
    struct connector *c = data;
    if (c->cursor_upload_pending) cursor_reupload(c);
    cursor_commit(c);
}

static void cursor_retry(struct connector *c) {
    int64_t now = monotonic_ns(), vblank = screen_next_vblank(&c->screen, now);
    ns_timer_arm(&c->cursor_timer, vblank ? vblank : now + cursor_period(c));
}

static void cursor_queue(struct connector *c) {
    c->cursor_dirty = true;
    if (cursor_blocked(c)) {
        cursor_retry(c);
        return;
    }
    int64_t now = monotonic_ns(), vblank = screen_next_vblank(&c->screen, now);
    int64_t at = vblank - cursor_lead(c);
    ns_timer_arm(&c->cursor_timer, vblank && at > now ? at : now);
}

static void connector_move_cursor(struct screen *screen, int x, int y) {
    struct connector *c = wl_container_of(screen, c, screen);
    c->cursor_x = x;
    c->cursor_y = y;
    int64_t input = c->kms->server->timing.pointer_event_ns;
    if (input) {
        if (!c->cursor_input_oldest) c->cursor_input_oldest = input;
        c->cursor_input_newest = input;
    }
    if (!c->crtc) return;
    if (c->kms->atomic) cursor_queue(c);
    else drm_move_cursor(c->kms->fd, c->crtc->id, x, y);
}

static void connector_destroy(struct screen *screen) {
    struct connector *c = wl_container_of(screen, c, screen);
    c->present_pending = false;
    if (c->wake_timer) wl_event_source_remove(c->wake_timer);
    if (c->flip_timer) wl_event_source_remove(c->flip_timer);
    ns_timer_finish(&c->cursor_timer);
    if (c->crtc) {
        c->crtc->owner = NULL;
        c->crtc->active = false;
    }
    buffer_unlock(c->queued);
    buffer_unlock(c->current);
    for (size_t k = 0; k < SCREEN_OVERLAYS; k++) {
        buffer_unlock(c->overlay_pending[k]);
        buffer_unlock(c->overlay_shown[k]);
    }
    for (int i = 0; i < CURSOR_SLOTS; i++) cursor_free(c, i);
    wl_list_remove(&c->link);
    free(c);
}

static const struct screen_impl connector_impl = {
    .test = connector_test,
    .commit = connector_commit,
    .formats = connector_formats,
    .overlay_formats = connector_overlay_formats,
    .device = connector_device,
    .overlays = connector_overlays,
    .gamma_size = connector_gamma_size,
    .degamma_size = connector_degamma_size,
    .cursor = connector_cursor,
    .move_cursor = connector_move_cursor,
    .destroy = connector_destroy,
};

static void present(struct connector *c, unsigned seq, unsigned sec, unsigned usec) {
    struct screen_present event = {
        .commit_seq = c->flip_seq, .presented = true, .seq = seq,
        .when = { .tv_sec = sec, .tv_nsec = (long)usec * 1000 },
        .refresh = c->screen.refresh ? (int)(1000000000000LL / c->screen.refresh) : 0,
        .flags = (c->flip_async ? 0 : WP_PRESENTATION_FEEDBACK_KIND_VSYNC) |
            WP_PRESENTATION_FEEDBACK_KIND_HW_CLOCK | WP_PRESENTATION_FEEDBACK_KIND_HW_COMPLETION,
    };
    screen_send_present(&c->screen, &event);
}

static void flip_armed(struct connector *c) {
    if (c->flip_timer) wl_event_source_timer_update(c->flip_timer, 250);
}

static void flip_disarmed(struct connector *c) {
    if (c->flip_timer) wl_event_source_timer_update(c->flip_timer, 0);
}

static int flip_watchdog(void *data) {
    struct connector *c = data;
    if (!c->flip_pending) return 0;
    tomoe_log(LOG_ERROR, "tomoe: kms %s flip event missing", c->screen.name);
    c->flip_pending = false;
    if (!c->flip_async) cursor_completed(c, true, 0);
    buffer_unlock(c->current);
    c->current = c->queued;
    c->queued = NULL;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    present(c, 0, (unsigned)now.tv_sec, (unsigned)(now.tv_nsec / 1000));
    if (session_active(c->kms->server)) screen_send_frame(&c->screen);
    return 0;
}

static void page_flip(void *data, uint32_t seq, uint32_t sec, uint32_t usec, uint32_t crtc_id) {
    bool cursor = (uintptr_t)data & 1;
    struct kms *kms = (void *)((uintptr_t)data & ~(uintptr_t)1);
    struct connector *c;
    wl_list_for_each(c, &kms->connectors, link) {
        if (!c->crtc || c->crtc->id != crtc_id) continue;
        int64_t when = (int64_t)sec * 1000000000 + (int64_t)usec * 1000;
        if ((cursor ? seq != 0 : !c->flip_async) && when > c->screen.vblank_ns)
            c->screen.vblank_ns = when;
        if (cursor) {
            c->cursor_inflight = false;
            cursor_completed(c, false, when);
            if (c->redraw && !c->flip_pending) {
                c->redraw = false;
                screen_schedule_frame(&c->screen);
            }
            if (c->cursor_dirty) cursor_queue(c);
            return;
        }
        if (!c->flip_pending) continue;
        flip_disarmed(c);
        c->flip_pending = false;
        overlay_promote(c);
        if (!c->flip_async) cursor_completed(c, true, when);
        buffer_unlock(c->current);
        c->current = c->queued;
        c->queued = NULL;
        present(c, seq, sec, usec);
        if (!session_active(kms->server)) return;
        bool redraw = c->redraw;
        c->redraw = false;
        screen_send_frame(&c->screen);
        if (redraw && !c->flip_pending) screen_schedule_frame(&c->screen);
        if (c->cursor_dirty) cursor_queue(c);
        return;
    }
}

static int drm_event(int fd, uint32_t mask, void *data) {
    drm_events(fd, page_flip);
    return 0;
}

static void add_modes(struct connector *c, struct drm_connector *info) {
    for (int i = 0; i < info->count_modes; i++) {
        drm_mode_info *copy = malloc(sizeof(*copy));
        struct screen_mode *mode = copy ? screen_add_mode(&c->screen, info->modes[i].hdisplay,
            info->modes[i].vdisplay, refresh_mhz(&info->modes[i]),
            info->modes[i].type & DRM_MODE_TYPE_PREFERRED) : NULL;
        if (!mode) {
            free(copy);
            continue;
        }
        *copy = info->modes[i];
        mode->data = copy;
        mode->interlaced = info->modes[i].flags & DRM_MODE_FLAG_INTERLACE;
    }
}

static struct connector *connector_find(struct kms *kms, uint32_t id) {
    struct connector *c;
    wl_list_for_each(c, &kms->connectors, link) if (c->id == id) return c;
    return NULL;
}

static struct non_desktop *non_desktop_find(struct kms *kms, uint32_t id) {
    struct non_desktop *nd;
    wl_list_for_each(nd, &kms->non_desktop, base.link) if (nd->base.id == id) return nd;
    return NULL;
}

static void connector_name(char *out, size_t size, const struct drm_connector *info) {
    const char *type = drm_connector_type_name(info->type);
    snprintf(out, size, "%s-%u", type ? type : "Unknown", info->type_id);
}

static uint32_t connector_crtcs(struct kms *kms, const struct drm_connector *info,
        struct crtc **kernel_crtc) {
    uint32_t possible = 0;
    for (int i = 0; i < info->count_encoders; i++) {
        struct drm_encoder *encoder = drm_encoder_get(kms->fd, info->encoders[i]);
        if (encoder) possible |= encoder->possible_crtcs;
        for (size_t j = 0; encoder && info->encoders[i] == info->encoder_id && j < kms->crtc_count; j++)
            if (kms->crtcs[j].id == encoder->crtc_id) *kernel_crtc = &kms->crtcs[j];
        drm_encoder_free(encoder);
    }
    return possible;
}

static void lease_disable(struct kms *kms, struct non_desktop *nd) {
    struct crtc *crtc = nd->crtc;
    int ret = 0;
    if (kms->atomic) {
        struct drm_atomic req;
        drm_atomic_init(&req);
        bool ok = drm_atomic_add(&req, nd->base.id, nd->props.id[PROP_CRTC_ID], 0) &&
            drm_atomic_add(&req, crtc->id, crtc->props.id[PROP_ACTIVE], 0) &&
            drm_atomic_add(&req, crtc->id, crtc->props.id[PROP_MODE_ID], 0);
        struct plane *planes[2] = { crtc->primary, crtc->cursor };
        for (size_t i = 0; ok && i < 2; i++)
            ok = !planes[i] || (drm_atomic_add(&req, planes[i]->id, planes[i]->props.id[PROP_FB_ID], 0) &&
                drm_atomic_add(&req, planes[i]->id, planes[i]->props.id[PROP_CRTC_ID], 0));
        ret = ok ? drm_atomic_commit(kms->fd, &req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL) : -ENOMEM;
        drm_atomic_finish(&req);
    } else if (!drm_set_crtc(kms->fd, crtc->id, 0, 0, 0, NULL, 0, NULL)) {
        ret = -EIO;
    }
    crtc->active = false;
    if (ret)
        tomoe_log(LOG_INFO, "tomoe: kms %s could not be turned off after its lease: %s",
            nd->base.name, strerror(-ret));
}

bool kms_lease_revoke(struct kms *kms, uint32_t lessee_id) {
    if (!lessee_id) return false;
    int ret = drm_revoke_lease(kms->fd, lessee_id);
    if (ret && ret != -ENOENT)
        tomoe_log(LOG_ERROR, "tomoe: DRM lease %u could not be revoked: %s", lessee_id,
            strerror(-ret));
    struct non_desktop *nd;
    wl_list_for_each(nd, &kms->non_desktop, base.link) {
        if (!nd->base.leased || nd->base.lessee_id != lessee_id) continue;
        lease_disable(kms, nd);
        nd->crtc->leased = false;
        nd->crtc = NULL;
        nd->base.leased = false;
        nd->base.lessee_id = 0;
        tomoe_log(LOG_WARNING, "tomoe: non-desktop connector %s lease %u ended", nd->base.name,
            lessee_id);
    }
    return !ret || ret == -ENOENT;
}

static bool crtc_awaited(struct kms *kms, const struct crtc *crtc) {
    struct connector *c;
    wl_list_for_each(c, &kms->connectors, link) if (!c->crtc && c->kernel_crtc == crtc) return true;
    return false;
}

static struct crtc *lease_crtc(struct kms *kms, const struct non_desktop *nd, uint32_t claimed) {
    struct crtc *found = NULL;
    for (size_t i = 0; i < kms->crtc_count && i < 32; i++) {
        struct crtc *crtc = &kms->crtcs[i];
        if (!(nd->base.possible_crtcs & (1u << i)) || (claimed & (1u << i)) || crtc->owner ||
                crtc->leased || !crtc->primary) continue;
        if (crtc == nd->kernel_crtc) return crtc;
        if (!found || (crtc_awaited(kms, found) && !crtc_awaited(kms, crtc))) found = crtc;
    }
    return found;
}

bool kms_lease_create(struct kms *kms, const uint32_t *conn_ids, size_t n_conns,
        int *lease_fd_out, uint32_t *lessee_id_out, uint32_t *crtc_ids_out, size_t *n_crtcs_out) {
    *lease_fd_out = -1;
    *lessee_id_out = 0;
    *n_crtcs_out = 0;
    if (!n_conns || n_conns > KMS_LEASE_CONNECTORS || !session_active(kms->server)) return false;
    struct non_desktop *picked[KMS_LEASE_CONNECTORS];
    struct crtc *crtcs[KMS_LEASE_CONNECTORS];
    uint32_t objects[KMS_LEASE_CONNECTORS * 4], count = 0, claimed = 0;
    for (size_t i = 0; i < n_conns; i++) {
        struct non_desktop *nd = non_desktop_find(kms, conn_ids[i]);
        for (size_t j = 0; nd && j < i; j++) if (picked[j] == nd) nd = NULL;
        struct crtc *crtc = nd && nd->base.connected && !nd->base.leased ?
            lease_crtc(kms, nd, claimed) : NULL;
        if (!crtc) {
            tomoe_log(LOG_WARNING, "tomoe: DRM lease refused: connector %u is %s", conn_ids[i],
                !nd ? "not offered" : nd->base.leased || !nd->base.connected ? "not available" :
                "without a free CRTC");
            return false;
        }
        claimed |= 1u << (crtc - kms->crtcs);
        picked[i] = nd;
        crtcs[i] = crtc;
        objects[count++] = nd->base.id;
        objects[count++] = crtc->id;
        objects[count++] = crtc->primary->id;
        if (crtc->cursor) objects[count++] = crtc->cursor->id;
    }
    uint32_t lessee = 0;
    int fd = drm_create_lease(kms->fd, objects, count, &lessee);
    if (fd < 0) {
        tomoe_log(LOG_ERROR, "tomoe: DRM lease of %zu connectors failed: %s", n_conns,
            strerror(-fd));
        return false;
    }
    for (size_t i = 0; i < n_conns; i++) {
        picked[i]->base.leased = true;
        picked[i]->base.lessee_id = lessee;
        picked[i]->crtc = crtcs[i];
        crtcs[i]->leased = true;
        crtc_ids_out[i] = crtcs[i]->id;
        tomoe_log(LOG_WARNING, "tomoe: non-desktop connector %s leased as %u with CRTC %u, "
            "primary plane %u%s", picked[i]->base.name, lessee, crtcs[i]->id,
            crtcs[i]->primary->id, crtcs[i]->cursor ? " and its cursor plane" : "");
    }
    *lease_fd_out = fd;
    *lessee_id_out = lessee;
    *n_crtcs_out = n_conns;
    return true;
}

struct wl_list *kms_lease_connectors(struct kms *kms) {
    return &kms->non_desktop;
}

int kms_lease_drm_fd(struct kms *kms) {
    return drm_open_non_master(kms->fd);
}

static void non_desktop_destroy(struct kms *kms, struct non_desktop *nd) {
    nd->base.connected = false;
    drm_lease_on_connector_remove(kms->server, &nd->base);
    if (nd->base.leased) kms_lease_revoke(kms, nd->base.lessee_id);
    wl_list_remove(&nd->base.link);
    free(nd->base.make);
    free(nd->base.model);
    free(nd->base.serial);
    free(nd->base.description);
    free(nd);
}

static void non_desktop_add(struct kms *kms, struct drm_connector *info, const struct props *props) {
    struct non_desktop *nd = calloc(1, sizeof(*nd));
    if (!nd) return;
    nd->base.id = info->id;
    nd->props = *props;
    connector_name(nd->base.name, sizeof(nd->base.name), info);
    nd->base.possible_crtcs = connector_crtcs(kms, info, &nd->kernel_crtc);
    struct drm_blob *edid = props->value[PROP_EDID] ?
        drm_blob_get(kms->fd, (uint32_t)props->value[PROP_EDID]) : NULL;
    if (edid) parse_edid(&nd->base.make, &nd->base.model, &nd->base.serial, edid->data,
        edid->length);
    drm_blob_free(edid);
    nd->edid_sum = edid_sum(kms->fd, &nd->props);
    if (asprintf(&nd->base.description, "%s %s %s (%s)", nd->base.make ? nd->base.make : "Unknown",
            nd->base.model ? nd->base.model : "Unknown",
            nd->base.serial ? nd->base.serial : "Unknown", nd->base.name) < 0)
        nd->base.description = NULL;
    nd->base.connected = true;
    wl_list_insert(kms->non_desktop.prev, &nd->base.link);
    tomoe_log(LOG_WARNING, "tomoe: non-desktop connector %s (%s) kept for DRM leases, %d modes",
        nd->base.name, nd->base.description ? nd->base.description : nd->base.name,
        info->count_modes);
    drm_lease_on_connector_add(kms->server, &nd->base);
}

static bool edid_is_non_desktop(const uint8_t *edid, size_t len) {
    static const uint8_t header[8] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
    if (!edid || len < 18 || memcmp(edid, header, sizeof(header)) != 0) return false;
    uint16_t mfg = ((uint16_t)edid[8] << 8) | edid[9];
    uint16_t prod = (uint16_t)edid[10] | ((uint16_t)edid[11] << 8);
    return mfg == 0x42d2 && prod == 0x1019;
}

static bool connector_is_non_desktop(int fd, const struct props *props) {
    if (props->value[PROP_NON_DESKTOP] != 0) return true;
    struct drm_blob *edid = props->value[PROP_EDID] ?
        drm_blob_get(fd, (uint32_t)props->value[PROP_EDID]) : NULL;
    if (!edid) return false;
    bool result = edid_is_non_desktop(edid->data, edid->length);
    drm_blob_free(edid);
    return result;
}

static void connector_add(struct kms *kms, struct drm_connector *info) {
    struct props props = {0};
    props_read(kms->fd, info->id, DRM_MODE_OBJECT_CONNECTOR, &props);
    if (connector_is_non_desktop(kms->fd, &props)) {
        non_desktop_add(kms, info, &props);
        return;
    }
    struct connector *c = calloc(1, sizeof(*c));
    if (!c) return;
    c->kms = kms;
    c->id = info->id;
    c->props = props;
    c->wake_timer = wl_event_loop_add_timer(wl_display_get_event_loop(kms->server->display),
        wake_fire, c);
    c->flip_timer = wl_event_loop_add_timer(wl_display_get_event_loop(kms->server->display),
        flip_watchdog, c);
    ns_timer_init(&c->cursor_timer, wl_display_get_event_loop(kms->server->display), cursor_fire, c);
    c->cursor_shown = -1;
    char name[64];
    connector_name(name, sizeof(name), info);
    screen_init(&c->screen, kms->server, &kms->impl, SCREEN_DRM, name);
    c->screen.suspended = !session_active(kms->server);
    c->screen.phys_width = (int32_t)info->mm_width;
    c->screen.phys_height = (int32_t)info->mm_height;
    c->screen.adaptive_sync_supported = c->props.value[PROP_VRR_CAPABLE] != 0;
    c->possible_crtcs = connector_crtcs(kms, info, &c->kernel_crtc);
    struct drm_blob *edid = c->props.value[PROP_EDID] ?
        drm_blob_get(kms->fd, (uint32_t)c->props.value[PROP_EDID]) : NULL;
    if (edid) parse_edid(&c->screen.make, &c->screen.model, &c->screen.serial, edid->data,
        edid->length);
    drm_blob_free(edid);
    c->edid_sum = edid_sum(kms->fd, &c->props);
    screen_describe(&c->screen);
    add_modes(c, info);
    struct screen_mode *preferred = screen_preferred_mode(&c->screen);
    if (preferred) {
        c->screen.width = preferred->width;
        c->screen.height = preferred->height;
        c->screen.refresh = preferred->refresh;
    }
    if (power_remembered(kms->server, c->screen.name)) {
        c->screen.power_off = true;
        c->relight = false;
    } else {
        c->relight = kms->started;
    }
    wl_list_insert(kms->connectors.prev, &c->link);
    tomoe_log(LOG_INFO, "tomoe: connector %s (%s)", c->screen.name, c->screen.description);
    if (log_verbosity >= LOG_INFO) log_kernel_state(c, "state before Tomoe");
    output_added(kms->server, &c->screen);
    tomoe_log(LOG_WARNING, "tomoe: output %s added: %s, %d modes, link-status %s", c->screen.name,
        info->connection == DRM_MODE_CONNECTED ? "connected" : "not connected", info->count_modes,
        link_status(&c->props));
}

static bool scan_connectors(struct kms *kms) {
    struct drm_res *res = drm_res_get(kms->fd);
    if (!res) {
        tomoe_log(LOG_ERROR, "tomoe: could not read the DRM resources; the outputs were not "
            "rescanned");
        return false;
    }
    struct connector *c, *next;
    wl_list_for_each_safe(c, next, &kms->connectors, link) {
        struct drm_connector *info = drm_connector_get(kms->fd, c->id, true);
        bool unreadable = !info;
        bool gone = !info || info->connection != DRM_MODE_CONNECTED;
        drm_connector_free(info);
        if (!gone) props_read(kms->fd, c->id, DRM_MODE_OBJECT_CONNECTOR, &c->props);
        uint64_t sum = gone ? 0 : edid_sum(kms->fd, &c->props);
        if (sum && sum != c->edid_sum)
            tomoe_log(LOG_INFO, "tomoe: kms %s reports a different EDID; adding it again",
                c->screen.name);
        if (gone || (sum && sum != c->edid_sum)) {
            tomoe_log(LOG_WARNING, "tomoe: output %s removed: %s", c->screen.name,
                gone ? (unreadable ? "the connector could not be read" :
                    "the connector reports it is disconnected") : "the EDID changed");
            if (c->crtc && session_active(kms->server)) {
                struct screen_update off = { .output = &c->screen };
                screen_state_init(&off.base);
                screen_state_set_enabled(&off.base, false);
                commit(&off, 1, false);
                screen_state_finish(&off.base);
            }
            screen_destroy(&c->screen);
            continue;
        }
        if (!c->crtc || !c->props.id[PROP_LINK_STATUS] ||
                c->props.value[PROP_LINK_STATUS] != DRM_MODE_LINK_STATUS_BAD) continue;
        tomoe_log(LOG_WARNING, "tomoe: kms %s link-status bad; lighting it again", c->screen.name);
        c->relight = true;
        c->screen.frame_pending = false;
        screen_schedule_frame(&c->screen);
    }
    struct non_desktop *nd, *nd_next;
    wl_list_for_each_safe(nd, nd_next, &kms->non_desktop, base.link) {
        struct drm_connector *info = drm_connector_get(kms->fd, nd->base.id, true);
        bool gone = !info || info->connection != DRM_MODE_CONNECTED;
        drm_connector_free(info);
        if (!gone) props_read(kms->fd, nd->base.id, DRM_MODE_OBJECT_CONNECTOR, &nd->props);
        uint64_t sum = gone ? 0 : edid_sum(kms->fd, &nd->props);
        bool changed = sum && sum != nd->edid_sum;
        if (!gone && !changed && connector_is_non_desktop(kms->fd, &nd->props)) continue;
        tomoe_log(LOG_WARNING, "tomoe: non-desktop connector %s removed: %s", nd->base.name,
            gone ? "the connector reports it is disconnected" : changed ? "the EDID changed" :
            "it is a desktop connector now");
        non_desktop_destroy(kms, nd);
    }
    for (int i = 0; i < res->count_connectors; i++) {
        if (connector_find(kms, res->connectors[i]) || non_desktop_find(kms, res->connectors[i]))
            continue;
        struct drm_connector *info = drm_connector_get(kms->fd, res->connectors[i], true);
        if (info && info->connection == DRM_MODE_CONNECTED && info->count_modes)
            connector_add(kms, info);
        drm_connector_free(info);
    }
    drm_res_free(res);
    return true;
}

static int drm_uevent(int fd, uint32_t mask, void *data) {
    struct kms *kms = data;
    char message[8192];
    bool changed = false;
    for (;;) {
        ssize_t length = recv(fd, message, sizeof(message) - 1, MSG_DONTWAIT | MSG_TRUNC);
        if (length <= 0) break;
        if ((size_t)length > sizeof(message) - 1) continue;
        message[length] = '\0';
        const char *action = NULL, *subsystem = NULL, *major = NULL, *minor = NULL;
        for (char *field = message; field < message + length; field += strlen(field) + 1) {
            if (!strncmp(field, "ACTION=", 7)) action = field + 7;
            else if (!strncmp(field, "SUBSYSTEM=", 10)) subsystem = field + 10;
            else if (!strncmp(field, "MAJOR=", 6)) major = field + 6;
            else if (!strncmp(field, "MINOR=", 6)) minor = field + 6;
        }
        if (!action || strcmp(action, "change")) continue;
        if (!subsystem || strcmp(subsystem, "drm")) continue;
        if (!major || !minor) continue;
        if (makedev((unsigned)strtoul(major, NULL, 10), (unsigned)strtoul(minor, NULL, 10)) !=
                kms->devnum) continue;
        changed = true;
    }
    if (!changed) return 0;
    bool active = session_active(kms->server);
    tomoe_log(LOG_WARNING, "tomoe: drm change event; the seat is %s, %s", active ? "active" : "inactive",
        active ? "scanning connectors" : "leaving the scan until it returns");
    if (active && scan_connectors(kms))
        tomoe_log(LOG_INFO, "tomoe: drm change event: the connectors were rescanned");
    return 0;
}

static char *selected_drm_devices;

void tomoe_select_drm_devices(const char *devices) {
    char *copy = strdup(devices);
    if (!copy) return;
    free(selected_drm_devices);
    selected_drm_devices = copy;
}

static char *primary_path(void) {
    const char *list = selected_drm_devices;
    if (list && *list) {
        size_t length = strcspn(list, ":");
        return strndup(list, length);
    }
    return drm_primary_node();
}

int kms_create(struct tomoe *s) {
    struct kms *kms = calloc(1, sizeof(*kms));
    char *path = primary_path();
    if (!kms || !path) {
        free(kms);
        free(path);
        tomoe_log(LOG_ERROR, "tomoe: no DRM device found");
        return -1;
    }
    kms->server = s;
    kms->fd = -1;
    kms->monitor_fd = -1;
    wl_list_init(&kms->connectors);
    wl_list_init(&kms->fbs);
    wl_list_init(&kms->non_desktop);
    drm_atomic_init(&kms->req);
    s->kms = kms;
    kms->fd = session_open(s, path, &kms->device);
    struct stat st;
    if (kms->fd < 0 || fstat(kms->fd, &st) != 0) {
        tomoe_log(LOG_ERROR, "tomoe: could not open %s", path);
        free(path);
        return -1;
    }
    tomoe_log(LOG_INFO, "tomoe: opened DRM device %s", path);
    free(path);
    kms->devnum = st.st_rdev;
    uint64_t cap = 0;
    drm_client_cap(kms->fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
    kms->atomic = !tomoe_test_flag("drm-legacy") &&
        drm_client_cap(kms->fd, DRM_CLIENT_CAP_ATOMIC, 1);
    kms->impl = connector_impl;
    kms->impl.late_frames = kms->atomic;
    kms->modifiers = drm_cap(kms->fd, DRM_CAP_ADDFB2_MODIFIERS, &cap) && cap;
    kms->async_atomic = drm_cap(kms->fd, DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP, &cap) && cap;
    kms->cursor_width = drm_cap(kms->fd, DRM_CAP_CURSOR_WIDTH, &cap) && cap ? cap : 64;
    kms->cursor_height = drm_cap(kms->fd, DRM_CAP_CURSOR_HEIGHT, &cap) && cap ? cap : 64;
    const char *wake = tomoe_test_flag_value("drm-wake-ms");
    kms->wake_ms = wake && *wake ? (unsigned)strtoul(wake, NULL, 10) : 5000;
    if (!read_resources(kms)) {
        tomoe_log(LOG_ERROR, "tomoe: DRM resources unavailable");
        return -1;
    }
    struct wl_event_loop *loop = wl_display_get_event_loop(s->display);
    kms->source = wl_event_loop_add_fd(loop, kms->fd, WL_EVENT_READABLE, drm_event, kms);
    kms->monitor_fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK,
        NETLINK_KOBJECT_UEVENT);
    if (kms->monitor_fd >= 0) {
        struct sockaddr_nl address = { .nl_family = AF_NETLINK, .nl_groups = 1 };
        if (bind(kms->monitor_fd, (struct sockaddr *)&address, sizeof(address)) == 0)
            kms->monitor_source = wl_event_loop_add_fd(loop, kms->monitor_fd,
                WL_EVENT_READABLE, drm_uevent, kms);
        else {
            close(kms->monitor_fd);
            kms->monitor_fd = -1;
        }
    }
    tomoe_log(LOG_INFO, "tomoe: DRM %s, modifiers %s, async flips %s, dark sinks lit at their "
        "preferred mode for %u ms first", kms->atomic ? "atomic" : "legacy",
        kms->modifiers ? "yes" : "no", kms->async_atomic ? "yes" : "no", kms->wake_ms);
    return kms->fd;
}

void kms_start(struct tomoe *s) {
    if (!s->kms) return;
    scan_connectors(s->kms);
    s->kms->started = true;
}

void kms_pause(struct tomoe *s) {
    struct kms *kms = s->kms;
    if (!kms) return;
    struct connector *c;
    wl_list_for_each(c, &kms->connectors, link) {
        c->screen.suspended = true;
        c->screen.frame_pending = false;
        flip_disarmed(c);
        c->flip_pending = false;
        c->cursor_inflight = c->redraw = false;
        overlay_promote(c);
        ns_timer_arm(&c->cursor_timer, 0);
        cursor_settle(c, false);
    }
    struct non_desktop *nd;
    wl_list_for_each(nd, &kms->non_desktop, base.link) {
        drm_lease_on_connector_remove(s, &nd->base);
        if (nd->base.leased) kms_lease_revoke(kms, nd->base.lessee_id);
    }
}

static struct crtc *kernel_crtc_for(struct connector *c) {
    struct crtc *found = NULL;
    struct drm_connector *info = drm_connector_get(c->kms->fd, c->id, true);
    if (info) {
        if (info->encoder_id) {
            struct drm_encoder *encoder = drm_encoder_get(c->kms->fd, info->encoder_id);
            if (encoder) {
                for (size_t i = 0; i < c->kms->crtc_count; i++)
                    if (c->kms->crtcs[i].id == encoder->crtc_id) {
                        found = &c->kms->crtcs[i];
                        break;
                    }
                drm_encoder_free(encoder);
            }
        }
        drm_connector_free(info);
    }
    return found ? found : c->kernel_crtc;
}

void kms_resume(struct tomoe *s) {
    struct kms *kms = s->kms;
    if (!kms) return;
    for (size_t i = 0; i < kms->crtc_count; i++) kms->crtcs[i].active = false;
    scan_connectors(kms);
    struct connector *c;
    wl_list_for_each(c, &kms->connectors, link) c->screen.suspended = false;
    struct non_desktop *nd;
    wl_list_for_each(nd, &kms->non_desktop, base.link) drm_lease_on_connector_add(s, &nd->base);
    wl_list_for_each(c, &kms->connectors, link) {
        if (!c->screen.enabled) continue;
        c->screen.frame_pending = false;
        if (c->screen.power_off) {
            if (!c->crtc) c->crtc = kernel_crtc_for(c);
            struct screen_state state;
            screen_state_init(&state);
            if (screen_commit(&c->screen, &state)) {
                surfaces_fifo_frame(&c->screen);
                continue;
            }
            tomoe_log(LOG_ERROR,
                "tomoe: output %s could not be blanked again after resume", c->screen.name);
            c->screen.power_off = false;
        }
        screen_schedule_frame(&c->screen);
    }
}

void kms_destroy(struct tomoe *s) {
    struct kms *kms = s->kms;
    if (!kms) return;
    struct connector *c, *next;
    wl_list_for_each_safe(c, next, &kms->connectors, link) screen_destroy(&c->screen);
    struct non_desktop *nd, *nd_next;
    wl_list_for_each_safe(nd, nd_next, &kms->non_desktop, base.link) non_desktop_destroy(kms, nd);
    while (!wl_list_empty(&kms->fbs)) {
        struct buffer *buffer = wl_container_of(kms->fbs.next, buffer, kms_fb.link);
        fb_destroy(&buffer->kms_fb.addon);
    }
    if (kms->source) wl_event_source_remove(kms->source);
    if (kms->monitor_source) wl_event_source_remove(kms->monitor_source);
    if (kms->monitor_fd >= 0) close(kms->monitor_fd);
    for (size_t i = 0; i < kms->plane_count; i++) format_set_finish(&kms->planes[i].formats);
    for (size_t i = 0; i < kms->crtc_count; i++) {
        if (kms->crtcs[i].mode_blob) drm_blob_destroy(kms->fd, kms->crtcs[i].mode_blob);
        if (kms->crtcs[i].gamma_blob) drm_blob_destroy(kms->fd, kms->crtcs[i].gamma_blob);
        if (kms->crtcs[i].degamma_blob) drm_blob_destroy(kms->fd, kms->crtcs[i].degamma_blob);
        if (kms->crtcs[i].ctm_blob) drm_blob_destroy(kms->fd, kms->crtcs[i].ctm_blob);
    }
    free(kms->crtcs);
    free(kms->planes);
    free(kms->lut);
    drm_atomic_finish(&kms->req);
    free(kms->plans);
    if (kms->fd >= 0) session_close(s, kms->device, kms->fd);
    free(kms);
    s->kms = NULL;
}
