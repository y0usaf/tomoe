#include "internal.h"
#include "png.h"
#include <ctype.h>
#include <drm/drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

static pv put(pv list, const char *key, pv value) {
    return pv_cons(value, pv_cons(pv_keyword(key), list));
}

static uint32_t agent_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

static void send_ptr_frame_res(struct wl_resource *pointer) {
    if (wl_resource_get_version(pointer) >= WL_POINTER_FRAME_SINCE_VERSION)
        wl_pointer_send_frame(pointer);
}

static struct wl_client *surface_client(struct surface *surface) {
    return surface && surface->resource ? wl_resource_get_client(surface->resource) : NULL;
}

static struct agent_lease *agent_lease_for_window(struct tomoe *s, uint32_t window_id) {
    for (size_t i = 0; i < TOMOE_AGENT_MAX; i++) {
        struct agent_lease *lease = &s->agent.leases[i];
        if (lease->active && lease->window_id == window_id) return lease;
    }
    return NULL;
}

static struct agent_lease *agent_lease_for_name(struct tomoe *s, const char *name) {
    if (!name || !*name) return NULL;
    for (size_t i = 0; i < TOMOE_AGENT_MAX; i++) {
        struct agent_lease *lease = &s->agent.leases[i];
        if (lease->active && !strcmp(lease->name, name)) return lease;
    }
    return NULL;
}

static struct agent_lease *agent_lease_free(struct tomoe *s) {
    for (size_t i = 0; i < TOMOE_AGENT_MAX; i++)
        if (!s->agent.leases[i].active) return &s->agent.leases[i];
    return NULL;
}

static void agent_emit(struct tomoe *s, uint32_t window_id, bool active, bool supervised,
        bool paused, bool pointer_valid, double x, double y, const char *name,
        const char *color, const char *tip, const char *session, const char *kind,
        const char *action, const char *detail) {
    if (!s) return;
    struct tomoe_event *event = policy_event_push(s, EV_AGENT);
    if (!event) return;
    char look[80];
    snprintf(look, sizeof(look), "%s|%s|%s", name ? name : "", color ? color : "",
        tip ? tip : "");
    event->id = window_id;
    event->state = (active ? 1u : 0u) | (supervised ? 2u : 0u) |
        (pointer_valid ? 4u : 0u) | (paused ? 8u : 0u);
    event->keycode = ++s->agent.seq;
    event->fx = x;
    event->fy = y;
    event->delta = shader_clock_now(s, animation_now());
    event->str[0] = policy_event_cstring(s, kind ? kind : "unlease");
    event->str[1] = policy_event_cstring(s, action ? action : "");
    event->str[2] = policy_event_cstring(s, detail ? detail : "");
    event->str[3] = policy_event_cstring(s, look);
    event->str[4] = policy_event_cstring(s, session ? session : "");
}

static void agent_clear_ptr(struct agent_lease *lease, bool send_leave) {
    struct surface *old = lease->ptr_surface;
    if (!old) return;
    struct tomoe *s = lease->server;
    detach(&lease->ptr_destroy);
    lease->ptr_surface = NULL;
    if (!send_leave || !s->seat || s->seat->pointer_state.focused_surface == old) return;
    struct wl_client *client = surface_client(old);
    struct seat_client *c = client ? seat_client_for(s->seat, client) : NULL;
    if (!c) return;
    uint32_t serial = wl_display_next_serial(s->display);
    struct wl_resource *resource;
    wl_resource_for_each(resource, &c->pointers) {
        wl_pointer_send_leave(resource, serial, old->resource);
        send_ptr_frame_res(resource);
    }
}

static void agent_clear_kbd(struct agent_lease *lease, bool send_leave) {
    struct surface *old = lease->kbd_surface;
    if (!old) return;
    struct tomoe *s = lease->server;
    detach(&lease->kbd_destroy);
    lease->kbd_surface = NULL;
    if (!send_leave || !s->seat || s->seat->keyboard_state.focused_surface == old) return;
    struct wl_client *client = surface_client(old);
    struct seat_client *c = client ? seat_client_for(s->seat, client) : NULL;
    if (!c) return;
    uint32_t serial = wl_display_next_serial(s->display);
    struct wl_resource *resource;
    wl_resource_for_each(resource, &c->keyboards)
        wl_keyboard_send_leave(resource, serial, old->resource);
}

static void agent_ptr_destroyed(struct wl_listener *listener, void *data) {
    struct agent_lease *lease = wl_container_of(listener, lease, ptr_destroy);
    detach(listener);
    lease->ptr_surface = NULL;
}

static void agent_kbd_destroyed(struct wl_listener *listener, void *data) {
    struct agent_lease *lease = wl_container_of(listener, lease, kbd_destroy);
    detach(listener);
    lease->kbd_surface = NULL;
}

static void agent_lease_reset(struct agent_lease *lease) {
    agent_clear_ptr(lease, true);
    agent_clear_kbd(lease, true);
    lease->active = false;
    lease->supervised = false;
    lease->paused = false;
    lease->pointer_valid = false;
    lease->window_id = 0;
    lease->pointer_x = 0;
    lease->pointer_y = 0;
    lease->name[0] = 0;
    lease->color[0] = 0;
    lease->tip[0] = 0;
    lease->session[0] = 0;
}

static void agent_set_paused(struct agent_lease *lease, bool paused, const char *reason) {
    if (!lease || !lease->active || lease->paused == paused) return;
    lease->paused = paused;
    if (paused) {
        agent_clear_ptr(lease, true);
        agent_clear_kbd(lease, true);
    }
    agent_emit(lease->server, lease->window_id, true, lease->supervised,
        lease->paused, lease->pointer_valid, lease->pointer_x, lease->pointer_y,
        lease->name, lease->color, lease->tip, lease->session,
        paused ? (reason ? reason : "pause") : "resume", "", "");
}

static void agent_lease_release(struct agent_lease *lease, const char *reason) {
    if (!lease) return;
    struct tomoe *s = lease->server;
    bool was_active = lease->active;
    uint32_t old_id = lease->window_id;
    bool old_sup = lease->supervised;
    char name[32], color[16], tip[16], session[64];
    snprintf(name, sizeof(name), "%s", lease->name);
    snprintf(color, sizeof(color), "%s", lease->color);
    snprintf(tip, sizeof(tip), "%s", lease->tip);
    snprintf(session, sizeof(session), "%s", lease->session);
    agent_lease_reset(lease);
    if (was_active)
        agent_emit(s, old_id, false, old_sup, false, false, 0, 0, name, color, tip,
            session, reason ? reason : "unlease", "", "");
}

void agent_unlease_reason(struct tomoe *s, const char *reason) {
    if (!s) return;
    for (size_t i = 0; i < TOMOE_AGENT_MAX; i++)
        if (s->agent.leases[i].active) agent_lease_release(&s->agent.leases[i], reason);
}

void agent_unlease(struct tomoe *s) {
    agent_unlease_reason(s, "unlease");
}

void agent_window_gone(struct tomoe *s, uint32_t id) {
    if (!s) return;
    if (s->agent.ai_window == id) agent_ai_reset(s);
    struct agent_lease *lease = agent_lease_for_window(s, id);
    if (lease) agent_lease_release(lease, "gone");
}

void agent_human_input(struct tomoe *s) {
    if (!s) return;
    for (size_t i = 0; i < TOMOE_AGENT_MAX; i++) {
        struct agent_lease *lease = &s->agent.leases[i];
        if (lease->active && lease->supervised) agent_set_paused(lease, true, "human");
    }
}

void agent_before_human_pointer(struct tomoe *s, struct surface *surface) {
    if (!s || !surface) return;
    for (size_t i = 0; i < TOMOE_AGENT_MAX; i++) {
        struct agent_lease *lease = &s->agent.leases[i];
        if (!lease->ptr_surface) continue;
        if (surface_client(lease->ptr_surface) == surface_client(surface))
            agent_clear_ptr(lease, true);
    }
}

void agent_before_human_keyboard(struct tomoe *s, struct surface *surface) {
    if (!s || !surface) return;
    struct wl_client *target_client = surface_client(surface);
    for (size_t i = 0; i < TOMOE_AGENT_MAX; i++) {
        struct agent_lease *lease = &s->agent.leases[i];
        if (!lease->active) continue;
        struct window *w = find_window(s, lease->window_id);
        struct surface *leased = w ? surface_of(w) : NULL;
        struct wl_client *leased_client = leased ? surface_client(leased) : NULL;
        bool same_client = (leased_client && leased_client == target_client) ||
            (lease->kbd_surface && surface_client(lease->kbd_surface) == target_client);
        if (same_client) {
            agent_clear_kbd(lease, true);
            agent_set_paused(lease, true, "human");
        }
    }
}

void agent_client_gone(struct tomoe *s, struct wl_client *client) {
    if (!s || !client) return;
    for (size_t i = 0; i < TOMOE_AGENT_MAX; i++) {
        struct agent_lease *lease = &s->agent.leases[i];
        if (lease->active) {
            struct window *w = find_window(s, lease->window_id);
            struct surface *leased = w ? surface_of(w) : NULL;
            if (leased && surface_client(leased) == client) {
                agent_lease_release(lease, "gone");
                continue;
            }
        }
        if (lease->ptr_surface && surface_client(lease->ptr_surface) == client)
            agent_clear_ptr(lease, false);
        if (lease->kbd_surface && surface_client(lease->kbd_surface) == client)
            agent_clear_kbd(lease, false);
    }
}

static bool agent_lease_matches(const struct agent_lease *lease, const char *agent,
        uint32_t window_id, const char *session) {
    if (!lease->active) return false;
    if (agent && *agent && strcmp(lease->name, agent)) return false;
    if (window_id && lease->window_id != window_id) return false;
    if (session && *session && strcmp(lease->session, session)) return false;
    return true;
}

static pv lease_plist(const struct agent_lease *lease) {
    pv list = pv_nil();
    list = put(list, "active", pv_bool(lease->active));
    list = put(list, "window", pv_uint(lease->active ? lease->window_id : 0));
    list = put(list, "supervised", pv_bool(lease->active && lease->supervised));
    list = put(list, "paused", pv_bool(lease->active && lease->paused));
    list = put(list, "mode", pv_cstring(!lease->active ? "none" :
        (lease->supervised ? "supervised" : "background")));
    list = put(list, "agent", pv_cstring(lease->name));
    list = put(list, "color", pv_cstring(lease->color));
    list = put(list, "tip", pv_cstring(lease->tip));
    list = put(list, "session", pv_cstring(lease->session));
    return pv_nreverse(list);
}

static pv lease_report(struct tomoe *s, const char *agent, const char *session) {
    struct agent_lease *primary = NULL;
    for (size_t i = 0; i < TOMOE_AGENT_MAX; i++)
        if (agent_lease_matches(&s->agent.leases[i], agent, 0, session)) {
            primary = &s->agent.leases[i];
            break;
        }
    pv list = pv_nil();
    list = put(list, "active", pv_bool(primary != NULL));
    list = put(list, "window", pv_uint(primary ? primary->window_id : 0));
    list = put(list, "supervised", pv_bool(primary && primary->supervised));
    list = put(list, "paused", pv_bool(primary && primary->paused));
    list = put(list, "mode", pv_cstring(!primary ? "none" :
        (primary->supervised ? "supervised" : "background")));
    list = put(list, "agent", pv_cstring(primary ? primary->name : ""));
    list = put(list, "color", pv_cstring(primary ? primary->color : ""));
    list = put(list, "tip", pv_cstring(primary ? primary->tip : ""));
    list = put(list, "session", pv_cstring(primary ? primary->session : ""));
    pv leases = pv_nil();
    for (size_t i = 0; i < TOMOE_AGENT_MAX; i++)
        if (agent_lease_matches(&s->agent.leases[i], agent, 0, session))
            leases = pv_cons(lease_plist(&s->agent.leases[i]), leases);
    list = put(list, "leases", pv_nreverse(leases));
    return pv_nreverse(list);
}

pv agent_status_pv(struct tomoe *s, const char *agent, const char *session) {
    return lease_report(s, agent, session);
}

pv agent_unlease_pv(struct tomoe *s, const char *agent, uint32_t window_id,
        const char *session, bool all, const char *reason) {
    if (!s) return pv_nil();
    const char *why = (reason && *reason) ? reason : "unlease";
    if (all) {
        agent_unlease_reason(s, why);
    } else if ((agent && *agent) || window_id || (session && *session)) {
        for (size_t i = 0; i < TOMOE_AGENT_MAX; i++) {
            struct agent_lease *lease = &s->agent.leases[i];
            if (agent_lease_matches(lease, agent, window_id, session))
                agent_lease_release(lease, why);
        }
    }
    return lease_report(s, agent, session);
}

pv agent_lease_pv(struct tomoe *s, uint32_t window_id, bool supervised, const char *agent,
        const char *color, const char *tip, const char *session) {
    if (lock_shields_input(s)) pv_error("session is locked.");
    if (!window_id) pv_error("window id is required.");
    struct window *w = find_window(s, window_id);
    struct surface *surface = w ? surface_of(w) : NULL;
    if (!w || !surface || !surface->resource)
        pv_error("window_gone: window %u is not mapped.", window_id);
    const char *name = (agent && *agent) ? agent : "default";
    const char *want_color = color ? color : "";
    const char *want_tip = tip ? tip : "";
    struct agent_lease *holder = agent_lease_for_window(s, window_id);
    if (holder && strcmp(holder->name, name))
        pv_error("window %u is already leased by %s.", window_id, holder->name);
    if (holder && holder->session[0] && (!session || strcmp(holder->session, session)))
        pv_error("not_leased: window %u is leased by another session.", window_id);
    if (!supervised) {
        if (s->focused == window_id)
            pv_error("window %u is focused by the human; pass supervised to work in it.", window_id);
        struct wl_client *human_kbd = surface_client(s->seat->keyboard_state.focused_surface);
        if (human_kbd && human_kbd == surface_client(surface))
            pv_error("window %u shares a client with the human-focused window; pass supervised.",
                window_id);
    }
    struct agent_lease *lease = agent_lease_for_name(s, name);
    if (lease && lease->window_id != window_id) {
        if (lease->session[0] && (!session || strcmp(lease->session, session)))
            pv_error("not_leased: agent %s belongs to another session.", name);
        agent_lease_release(lease, "unlease");
    }
    lease = holder ? holder : agent_lease_free(s);
    if (!lease) pv_error("no free agent lease slot.");
    if (!lease->active) {
        lease->server = s;
        lease->active = false;
    }
    agent_clear_ptr(lease, true);
    agent_clear_kbd(lease, true);
    lease->server = s;
    lease->active = true;
    lease->supervised = supervised;
    lease->paused = false;
    lease->window_id = window_id;
    lease->pointer_valid = false;
    lease->pointer_x = 0;
    lease->pointer_y = 0;
    snprintf(lease->name, sizeof(lease->name), "%s", name);
    snprintf(lease->color, sizeof(lease->color), "%s", want_color);
    snprintf(lease->tip, sizeof(lease->tip), "%s", want_tip);
    snprintf(lease->session, sizeof(lease->session), "%s", session ? session : "");
    agent_emit(s, window_id, true, supervised, false, false, 0, 0, lease->name,
        lease->color, lease->tip, lease->session, "lease", "", "");
    return lease_report(s, name, session);
}

static uint32_t parse_button(const char *name) {
    if (!name || !*name || !strcasecmp(name, "left")) return BTN_LEFT;
    if (!strcasecmp(name, "right")) return BTN_RIGHT;
    if (!strcasecmp(name, "middle")) return BTN_MIDDLE;
    if (!strcasecmp(name, "side")) return BTN_SIDE;
    if (!strcasecmp(name, "extra")) return BTN_EXTRA;
    char *end = NULL;
    unsigned long code = strtoul(name, &end, 10);
    if (end && *end == '\0' && code > 0 && code < 0xffff) return (uint32_t)code;
    pv_error("unknown pointer button: %s", name);
}

static uint32_t mod_mask_for(struct txkb_keymap *km, const char *name) {
    txkb_mod_index_t idx = txkb_keymap_mod_get_index(km, name);
    return idx != TXKB_MOD_INVALID ? (1u << idx) : 0;
}

static bool find_keycode_for_sym(struct txkb_keymap *km, txkb_keysym_t sym,
        uint32_t *evdev_code, bool *need_shift) {
    txkb_keycode_t min_kc = txkb_keymap_min_keycode(km);
    txkb_keycode_t max_kc = txkb_keymap_max_keycode(km);
    for (txkb_layout_index_t level = 0; level < 2; level++) {
        for (txkb_keycode_t kc = min_kc; kc <= max_kc; kc++) {
            const txkb_keysym_t *syms = NULL;
            int n = txkb_keymap_key_get_syms_by_level(km, kc, 0, level, &syms);
            for (int i = 0; i < n; i++) {
                if (syms[i] == sym && kc >= 8) {
                    *evdev_code = kc - 8;
                    *need_shift = level == 1;
                    return true;
                }
            }
        }
    }
    return false;
}

static txkb_keysym_t resolve_key_token(const char *token) {
    if (!strcasecmp(token, "enter")) return TXKB_KEY_Return;
    if (!strcasecmp(token, "esc")) return TXKB_KEY_Escape;
    if (!strcasecmp(token, "backspace")) return TXKB_KEY_BackSpace;
    if (!strcasecmp(token, "space")) return TXKB_KEY_space;
    if (!strcasecmp(token, "tab")) return txkb_keysym_from_name("Tab", TXKB_KEYSYM_NO_FLAGS);
    if (!strcasecmp(token, "del") || !strcasecmp(token, "delete"))
        return txkb_keysym_from_name("Delete", TXKB_KEYSYM_NO_FLAGS);
    if (!strcasecmp(token, "pgup") || !strcasecmp(token, "pageup"))
        return txkb_keysym_from_name("Page_Up", TXKB_KEYSYM_NO_FLAGS);
    if (!strcasecmp(token, "pgdn") || !strcasecmp(token, "pagedown"))
        return txkb_keysym_from_name("Page_Down", TXKB_KEYSYM_NO_FLAGS);
    if (!strcmp(token, "+")) return txkb_keysym_from_name("plus", TXKB_KEYSYM_NO_FLAGS);
    if (!strcmp(token, "-")) return txkb_keysym_from_name("minus", TXKB_KEYSYM_NO_FLAGS);
    if (strlen(token) == 1) {
        txkb_keysym_t sym = txkb_utf32_to_keysym((unsigned char)token[0]);
        if (sym != TXKB_KEY_NoSymbol) return sym;
    }
    txkb_keysym_t sym = txkb_keysym_from_name(token, TXKB_KEYSYM_NO_FLAGS);
    if (sym == TXKB_KEY_NoSymbol)
        sym = txkb_keysym_from_name(token, TXKB_KEYSYM_CASE_INSENSITIVE);
    return sym;
}

static bool next_utf8(const char **cursor, uint32_t *out) {
    const unsigned char *s = (const unsigned char *)*cursor;
    if (!*s) return false;
    uint32_t cp;
    size_t n;
    if (s[0] < 0x80) { cp = s[0]; n = 1; }
    else if ((s[0] & 0xe0) == 0xc0 && (s[1] & 0xc0) == 0x80) {
        cp = ((uint32_t)(s[0] & 0x1f) << 6) | (s[1] & 0x3f); n = 2;
    } else if ((s[0] & 0xf0) == 0xe0 && (s[1] & 0xc0) == 0x80 && (s[2] & 0xc0) == 0x80) {
        cp = ((uint32_t)(s[0] & 0x0f) << 12) | ((uint32_t)(s[1] & 0x3f) << 6) | (s[2] & 0x3f); n = 3;
    } else if ((s[0] & 0xf8) == 0xf0 && (s[1] & 0xc0) == 0x80 && (s[2] & 0xc0) == 0x80 &&
            (s[3] & 0xc0) == 0x80) {
        cp = ((uint32_t)(s[0] & 0x07) << 18) | ((uint32_t)(s[1] & 0x3f) << 12) |
            ((uint32_t)(s[2] & 0x3f) << 6) | (s[3] & 0x3f); n = 4;
    } else {
        *cursor += 1;
        *out = 0;
        return true;
    }
    *cursor += n;
    *out = cp;
    return true;
}

static void bg_pointer_enter_or_move(struct agent_lease *lease, struct seat_client *c,
        struct surface *surface, double x, double y, uint32_t now) {
    struct tomoe *s = lease->server;
    wl_fixed_t fx = wl_fixed_from_double(x);
    wl_fixed_t fy = wl_fixed_from_double(y);
    struct wl_resource *resource;
    if (lease->ptr_surface != surface) {
        agent_clear_ptr(lease, true);
        uint32_t serial = wl_display_next_serial(s->display);
        wl_resource_for_each(resource, &c->pointers) {
            wl_pointer_send_enter(resource, serial, surface->resource, fx, fy);
            send_ptr_frame_res(resource);
        }
        listen(&lease->ptr_destroy, &surface->events.destroy, agent_ptr_destroyed);
        lease->ptr_surface = surface;
    } else {
        wl_resource_for_each(resource, &c->pointers) {
            wl_pointer_send_motion(resource, now, fx, fy);
            send_ptr_frame_res(resource);
        }
    }
}

static void bg_pointer_button(struct tomoe *s, struct seat_client *c, uint32_t time,
        uint32_t button, uint32_t state) {
    uint32_t serial = wl_display_next_serial(s->display);
    struct wl_resource *resource;
    wl_resource_for_each(resource, &c->pointers) {
        wl_pointer_send_button(resource, serial, time, button, state);
        send_ptr_frame_res(resource);
    }
}


static void bg_pointer_axis(struct seat_client *c, uint32_t time, uint32_t orientation,
        double value, int32_t discrete) {
    struct wl_resource *resource;
    wl_resource_for_each(resource, &c->pointers) {
        uint32_t version = wl_resource_get_version(resource);
        if (version >= WL_POINTER_AXIS_SOURCE_SINCE_VERSION)
            wl_pointer_send_axis_source(resource, WL_POINTER_AXIS_SOURCE_WHEEL);
        if (version >= WL_POINTER_AXIS_RELATIVE_DIRECTION_SINCE_VERSION)
            wl_pointer_send_axis_relative_direction(resource, orientation,
                WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL);
        if (version >= WL_POINTER_AXIS_VALUE120_SINCE_VERSION)
            wl_pointer_send_axis_value120(resource, orientation, discrete);
        else if (version >= WL_POINTER_AXIS_DISCRETE_SINCE_VERSION)
            wl_pointer_send_axis_discrete(resource, orientation, discrete / 120);
        wl_pointer_send_axis(resource, time, orientation, wl_fixed_from_double(value));
    }
}

static void bg_pointer_frame(struct seat_client *c) {
    struct wl_resource *resource;
    wl_resource_for_each(resource, &c->pointers) send_ptr_frame_res(resource);
}

static void bg_keyboard_enter(struct agent_lease *lease, struct seat_client *c,
        struct surface *surface) {
    struct tomoe *s = lease->server;
    if (lease->kbd_surface == surface) return;
    agent_clear_kbd(lease, true);
    struct wl_array empty = { 0 };
    uint32_t serial = wl_display_next_serial(s->display);
    struct wl_resource *resource;
    wl_resource_for_each(resource, &c->keyboards)
        wl_keyboard_send_enter(resource, serial, surface->resource, &empty);
    listen(&lease->kbd_destroy, &surface->events.destroy, agent_kbd_destroyed);
    lease->kbd_surface = surface;
}

static void bg_keyboard_mods(struct tomoe *s, struct seat_client *c, uint32_t mod_mask) {
    uint32_t serial = wl_display_next_serial(s->display);
    struct wl_resource *resource;
    wl_resource_for_each(resource, &c->keyboards)
        wl_keyboard_send_modifiers(resource, serial, mod_mask, 0, 0, 0);
}

static void bg_keyboard_key(struct tomoe *s, struct seat_client *c, uint32_t time,
        uint32_t key, uint32_t state) {
    uint32_t serial = wl_display_next_serial(s->display);
    struct wl_resource *resource;
    wl_resource_for_each(resource, &c->keyboards)
        wl_keyboard_send_key(resource, serial, time, key, state);
}

static void send_key_event(struct tomoe *s, struct agent_lease *lease, struct seat_client *c,
        struct surface *surface, uint32_t evdev_code, uint32_t mod_mask) {
    uint32_t now = agent_now_ms();
    if (lease->supervised) {
        struct keyboard_modifiers mods = { .depressed = mod_mask };
        struct keyboard_modifiers zero = { 0 };
        seat_keyboard_enter(s->seat, surface, NULL, 0, &mods);
        seat_keyboard_send_modifiers(s->seat, &mods);
        seat_keyboard_send_key(s->seat, now, evdev_code, WL_KEYBOARD_KEY_STATE_PRESSED);
        seat_keyboard_send_key(s->seat, now + 1, evdev_code, WL_KEYBOARD_KEY_STATE_RELEASED);
        if (mod_mask) seat_keyboard_send_modifiers(s->seat, &zero);
    } else {
        bg_keyboard_enter(lease, c, surface);
        bg_keyboard_mods(s, c, mod_mask);
        bg_keyboard_key(s, c, now, evdev_code, WL_KEYBOARD_KEY_STATE_PRESSED);
        bg_keyboard_key(s, c, now + 1, evdev_code, WL_KEYBOARD_KEY_STATE_RELEASED);
        if (mod_mask) bg_keyboard_mods(s, c, 0);
    }
}

pv agent_act_pv(struct tomoe *s, uint32_t window_id, const char *action,
        double x, double y, double dx, double dy, const char *button,
        int count, const char *text, const char *key, const char *agent,
        const char *session) {
    if (lock_shields_input(s)) pv_error("session is locked.");
    struct agent_lease *lease = agent_lease_for_window(s, window_id);
    if (!lease) pv_error("not_leased: window %u is not leased.", window_id);
    if (agent && *agent && strcmp(agent, lease->name))
        pv_error("not_leased: window %u is leased by %s.", window_id, lease->name);
    if (lease->session[0] && (!session || strcmp(lease->session, session)))
        pv_error("not_leased: window %u is leased by another session.", window_id);
    struct window *w = find_window(s, window_id);
    struct surface *surface = w ? surface_of(w) : NULL;
    if (!w || !surface || !surface->resource) {
        agent_lease_release(lease, "gone");
        pv_error("window_gone: window %u is no longer mapped.", window_id);
    }
    struct wl_client *client = surface_client(surface);
    struct seat_client *c = seat_client_for(s->seat, client);
    if (!c) pv_error("window %u has no seat binding.", window_id);

    bool supervised = lease->supervised;
    bool human_on_client = s->focused == window_id ||
        surface_client(s->seat->keyboard_state.focused_surface) == client;
    if (!strcmp(action, "resume")) {
        if (!supervised && human_on_client)
            pv_error("lease_paused: lease on window %u is paused while human is active.", window_id);
        agent_set_paused(lease, false, "resume");
        wl_display_flush_clients(s->display);
        pv out = pv_nil();
        out = put(out, "ok", pv_bool(true));
        out = put(out, "window", pv_uint(window_id));
        out = put(out, "action", pv_cstring("resume"));
        out = put(out, "agent", pv_cstring(lease->name));
        out = put(out, "mode", pv_cstring(supervised ? "supervised" : "background"));
        return pv_nreverse(out);
    }
    bool is_pointer = !strcmp(action, "move") || !strcmp(action, "click") ||
        !strcmp(action, "double_click") || !strcmp(action, "scroll") ||
        !strcmp(action, "drag");
    bool is_keyboard = !strcmp(action, "key") || !strcmp(action, "type");
    if (!is_pointer && !is_keyboard) pv_error("unknown action: %s", action);

    if (!supervised && human_on_client) {
        agent_set_paused(lease, true, "human");
        pv_error("lease_paused: lease on window %u is paused while human is active.", window_id);
    }
    if (lease->paused)
        pv_error("lease_paused: lease on window %u is paused.", window_id);
    if (!supervised && is_pointer &&
            surface_client(s->seat->pointer_state.focused_surface) == client)
        pv_error("human pointer is currently over window %u.", window_id);

    if (is_pointer) {
        if (wl_list_empty(&c->pointers))
            pv_error("window %u has no pointer on seat0.", window_id);
        uint32_t now = agent_now_ms();
        if (supervised) {
            if (s->seat->pointer_state.focused_surface != surface)
                seat_pointer_enter(s->seat, surface, x, y);
            else
                seat_pointer_send_motion(s->seat, now, x, y);
            seat_pointer_send_frame(s->seat);
        } else {
            bg_pointer_enter_or_move(lease, c, surface, x, y, now);
        }
        lease->pointer_valid = true;
        lease->pointer_x = x;
        lease->pointer_y = y;
        if (!strcmp(action, "click") || !strcmp(action, "double_click")) {
            uint32_t code = parse_button(button);
            int clicks = !strcmp(action, "double_click") ? 2 : (count > 0 ? count : 1);
            if (clicks > 4) clicks = 4;
            for (int i = 0; i < clicks; i++) {
                uint32_t t0 = now + (uint32_t)(i * 2);
                uint32_t t1 = t0 + 1;
                if (supervised) {
                    seat_pointer_send_button(s->seat, t0, code, WL_POINTER_BUTTON_STATE_PRESSED);
                    seat_pointer_send_frame(s->seat);
                    seat_pointer_send_button(s->seat, t1, code, WL_POINTER_BUTTON_STATE_RELEASED);
                    seat_pointer_send_frame(s->seat);
                } else {
                    bg_pointer_button(s, c, t0, code, WL_POINTER_BUTTON_STATE_PRESSED);
                    bg_pointer_button(s, c, t1, code, WL_POINTER_BUTTON_STATE_RELEASED);
                }
            }
        } else if (!strcmp(action, "scroll")) {
            if (supervised) {
                if (dy != 0.0)
                    seat_pointer_send_axis(s->seat, now, WL_POINTER_AXIS_VERTICAL_SCROLL, dy,
                        dy > 0 ? 120 : -120, WL_POINTER_AXIS_SOURCE_WHEEL,
                        WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL);
                if (dx != 0.0)
                    seat_pointer_send_axis(s->seat, now, WL_POINTER_AXIS_HORIZONTAL_SCROLL, dx,
                        dx > 0 ? 120 : -120, WL_POINTER_AXIS_SOURCE_WHEEL,
                        WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL);
                seat_pointer_send_frame(s->seat);
            } else {
                if (dy != 0.0)
                    bg_pointer_axis(c, now, WL_POINTER_AXIS_VERTICAL_SCROLL, dy,
                        dy > 0 ? 120 : -120);
                if (dx != 0.0)
                    bg_pointer_axis(c, now, WL_POINTER_AXIS_HORIZONTAL_SCROLL, dx,
                        dx > 0 ? 120 : -120);
                bg_pointer_frame(c);
            }
        } else if (!strcmp(action, "drag")) {
            uint32_t code = parse_button(button);
            int steps = count > 1 ? count : 12;
            if (steps > 64) steps = 64;
            if (supervised) {
                seat_pointer_send_button(s->seat, now, code, WL_POINTER_BUTTON_STATE_PRESSED);
                seat_pointer_send_frame(s->seat);
                for (int i = 1; i <= steps; i++) {
                    double t = (double)i / (double)steps;
                    double px = x + (dx - x) * t;
                    double py = y + (dy - y) * t;
                    seat_pointer_send_motion(s->seat, now + (uint32_t)i, px, py);
                    seat_pointer_send_frame(s->seat);
                }
                seat_pointer_send_button(s->seat, now + (uint32_t)(steps + 1), code,
                    WL_POINTER_BUTTON_STATE_RELEASED);
                seat_pointer_send_frame(s->seat);
            } else {
                bg_pointer_button(s, c, now, code, WL_POINTER_BUTTON_STATE_PRESSED);
                for (int i = 1; i <= steps; i++) {
                    double t = (double)i / (double)steps;
                    double px = x + (dx - x) * t;
                    double py = y + (dy - y) * t;
                    bg_pointer_enter_or_move(lease, c, surface, px, py, now + (uint32_t)i);
                }
                bg_pointer_button(s, c, now + (uint32_t)(steps + 1), code,
                    WL_POINTER_BUTTON_STATE_RELEASED);
            }
            lease->pointer_x = dx;
            lease->pointer_y = dy;
        }
    } else {
        if (wl_list_empty(&c->keyboards))
            pv_error("window %u has no keyboard on seat0.", window_id);
        struct keymap_slot *slot = input_logical_keymap(s);
        if (!slot || !slot->keymap)
            pv_error("no active keyboard keymap.");
        struct txkb_keymap *km = slot->keymap;
        uint32_t shift_mask = mod_mask_for(km, TXKB_MOD_NAME_SHIFT);
        if (!strcmp(action, "key")) {
            if (!key || !*key) pv_error("key action requires a key name.");
            uint32_t mod_mask = 0;
            const char *p = key;
            const char *last = key;
            if (strcmp(key, "+") != 0) {
                for (const char *plus = strchr(p, '+'); plus; plus = strchr(p, '+')) {
                    size_t len = (size_t)(plus - p);
                    if (len == 0) break;
                    if ((len == 4 && !strncasecmp(p, "ctrl", 4)) ||
                            (len == 7 && !strncasecmp(p, "control", 7)))
                        mod_mask |= mod_mask_for(km, TXKB_MOD_NAME_CTRL);
                    else if (len == 5 && !strncasecmp(p, "shift", 5))
                        mod_mask |= shift_mask;
                    else if ((len == 3 && !strncasecmp(p, "alt", 3)) ||
                            (len == 4 && !strncasecmp(p, "mod1", 4)))
                        mod_mask |= mod_mask_for(km, TXKB_MOD_NAME_ALT);
                    else if ((len == 5 && !strncasecmp(p, "super", 5)) ||
                            (len == 4 && !strncasecmp(p, "logo", 4)) ||
                            (len == 4 && !strncasecmp(p, "meta", 4)) ||
                            (len == 4 && !strncasecmp(p, "mod4", 4)))
                        mod_mask |= mod_mask_for(km, TXKB_MOD_NAME_LOGO);
                    else
                        pv_error("unknown modifier in key chord: %s", key);
                    p = plus + 1;
                    last = p;
                }
            }
            txkb_keysym_t sym = resolve_key_token(last);
            if (sym == TXKB_KEY_NoSymbol) pv_error("unknown keysym: %s", last);
            uint32_t code = 0;
            bool need_shift = false;
            if (!find_keycode_for_sym(km, sym, &code, &need_shift)) {
                txkb_keysym_t lower = txkb_keysym_to_lower(sym);
                if (lower != sym && find_keycode_for_sym(km, lower, &code, &need_shift))
                    need_shift = true;
                else
                    pv_error("keysym not present in active keymap: %s", last);
            }
            if (need_shift) mod_mask |= shift_mask;
            send_key_event(s, lease, c, surface, code, mod_mask);
        } else {
            if (!text) pv_error("type action requires text.");
            const char *cursor = text;
            uint32_t cp = 0;
            while (next_utf8(&cursor, &cp)) {
                if (!cp) continue;
                txkb_keysym_t sym;
                if (cp == '\n' || cp == '\r') sym = TXKB_KEY_Return;
                else if (cp == '\t') sym = txkb_keysym_from_name("Tab", TXKB_KEYSYM_NO_FLAGS);
                else sym = txkb_utf32_to_keysym(cp);
                if (sym == TXKB_KEY_NoSymbol) continue;
                uint32_t code = 0;
                bool need_shift = false;
                if (!find_keycode_for_sym(km, sym, &code, &need_shift)) continue;
                send_key_event(s, lease, c, surface, code, need_shift ? shift_mask : 0);
            }
        }
    }
    char detail[64] = "";
    if (!strcmp(action, "click") || !strcmp(action, "double_click")) {
        snprintf(detail, sizeof(detail), "%s", (button && *button) ? button : "left");
    } else if (!strcmp(action, "scroll")) {
        snprintf(detail, sizeof(detail), "%s",
            dy > 0 ? "down" : dy < 0 ? "up" : dx > 0 ? "right" : dx < 0 ? "left" : "");
    } else if (!strcmp(action, "key") && key) {
        snprintf(detail, sizeof(detail), "%.48s", key);
    } else if (!strcmp(action, "type") && text) {
        const char *cursor = text;
        uint32_t cp = 0, chars = 0;
        while (next_utf8(&cursor, &cp)) if (cp) chars++;
        snprintf(detail, sizeof(detail), "%u ch", chars);
    }
    agent_emit(s, window_id, true, supervised, lease->paused, lease->pointer_valid,
        lease->pointer_x, lease->pointer_y, lease->name, lease->color, lease->tip,
        lease->session, "act", action, detail);
    wl_display_flush_clients(s->display);
    pv out = pv_nil();
    out = put(out, "ok", pv_bool(true));
    out = put(out, "window", pv_uint(window_id));
    out = put(out, "action", pv_cstring(action));
    out = put(out, "agent", pv_cstring(lease->name));
    out = put(out, "mode", pv_cstring(supervised ? "supervised" : "background"));
    return pv_nreverse(out);
}

void agent_ai_reset(struct tomoe *s) {
    if (!s || !s->ai_seat) return;
    seat_keyboard_clear_focus(s->ai_seat);
    seat_pointer_clear_focus(s->ai_seat);
    s->agent.ai_window = 0;
    s->agent.ai_session[0] = 0;
}

pv agent_ai_clear_pv(struct tomoe *s, const char *session) {
    if (!s || !s->ai_seat) return pv_nil();
    if (session && *session && strcmp(s->agent.ai_session, session)) return pv_nil();
    agent_ai_reset(s);
    if (s->display) wl_display_flush_clients(s->display);
    return pv_nil();
}

static struct surface *ai_require(struct tomoe *s, uint32_t window_id,
        const char *session) {
    if (!s || !s->ai_seat) pv_error("seat-ai is unavailable.");
    if (lock_shields_input(s)) pv_error("session is locked.");
    if (!window_id) pv_error("window id is required.");
    if (!session || !*session) pv_error("agent_session required.");
    if (s->agent.ai_session[0] && strcmp(s->agent.ai_session, session))
        pv_error("seat-ai is owned by another agent session.");
    struct window *w = find_window(s, window_id);
    struct surface *surface = w ? surface_of(w) : NULL;
    if (!w || !surface || !surface->resource)
        pv_error("window_gone: window %u is not mapped.", window_id);
    struct wl_client *client = surface_client(surface);
    if (!client || !seat_client_for(s->ai_seat, client))
        pv_error("window %u has no seat-ai binding.", window_id);
    return surface;
}

static void ai_focus_keyboard(struct tomoe *s, uint32_t window_id, struct surface *surface,
        const char *session) {
    struct seat *seat = s->ai_seat;
    if (seat->keyboard_state.focused_surface != surface) {
        struct keyboard_modifiers zero = { 0 };
        if (seat->pointer_state.focused_surface &&
                seat->pointer_state.focused_surface != surface)
            seat_pointer_clear_focus(seat);
        seat_keyboard_enter(seat, surface, NULL, 0, &zero);
    }
    s->agent.ai_window = window_id;
    snprintf(s->agent.ai_session, sizeof(s->agent.ai_session), "%s", session);
}

static void ai_focus_pointer(struct tomoe *s, uint32_t window_id, struct surface *surface,
        const char *session, double x, double y) {
    struct seat *seat = s->ai_seat;
    if (seat->keyboard_state.focused_surface != surface) {
        struct keyboard_modifiers zero = { 0 };
        seat_keyboard_enter(seat, surface, NULL, 0, &zero);
    }
    if (seat->pointer_state.focused_surface != surface)
        seat_pointer_enter(seat, surface, x, y);
    else
        seat_pointer_send_motion(seat, agent_now_ms(), x, y);
    seat_pointer_send_frame(seat);
    s->agent.ai_window = window_id;
    snprintf(s->agent.ai_session, sizeof(s->agent.ai_session), "%s", session);
}

static void ai_send_key(struct seat *seat, uint32_t code, uint32_t mod_mask) {
    uint32_t now = agent_now_ms();
    struct keyboard_modifiers mods = { .depressed = mod_mask };
    struct keyboard_modifiers zero = { 0 };
    if (mod_mask) seat_keyboard_send_modifiers(seat, &mods);
    seat_keyboard_send_key(seat, now, code, WL_KEYBOARD_KEY_STATE_PRESSED);
    seat_keyboard_send_key(seat, now + 1, code, WL_KEYBOARD_KEY_STATE_RELEASED);
    if (mod_mask) seat_keyboard_send_modifiers(seat, &zero);
}

static void ai_key_chord(struct tomoe *s, struct seat_client *c, const char *key) {
    if (wl_list_empty(&c->keyboards))
        pv_error("window has no keyboard on seat-ai.");
    struct keymap_slot *slot = input_logical_keymap(s);
    if (!slot || !slot->keymap) pv_error("no active keyboard keymap.");
    struct txkb_keymap *km = slot->keymap;
    uint32_t shift_mask = mod_mask_for(km, TXKB_MOD_NAME_SHIFT);
    if (!key || !*key) pv_error("agent_key requires a key name.");
    uint32_t mod_mask = 0;
    const char *p = key;
    const char *last = key;
    if (strcmp(key, "+") != 0) {
        for (const char *plus = strchr(p, '+'); plus; plus = strchr(p, '+')) {
            size_t len = (size_t)(plus - p);
            if (len == 0) break;
            if ((len == 4 && !strncasecmp(p, "ctrl", 4)) ||
                    (len == 7 && !strncasecmp(p, "control", 7)))
                mod_mask |= mod_mask_for(km, TXKB_MOD_NAME_CTRL);
            else if (len == 5 && !strncasecmp(p, "shift", 5))
                mod_mask |= shift_mask;
            else if ((len == 3 && !strncasecmp(p, "alt", 3)) ||
                    (len == 4 && !strncasecmp(p, "mod1", 4)))
                mod_mask |= mod_mask_for(km, TXKB_MOD_NAME_ALT);
            else if ((len == 5 && !strncasecmp(p, "super", 5)) ||
                    (len == 4 && !strncasecmp(p, "logo", 4)) ||
                    (len == 4 && !strncasecmp(p, "meta", 4)) ||
                    (len == 4 && !strncasecmp(p, "mod4", 4)))
                mod_mask |= mod_mask_for(km, TXKB_MOD_NAME_LOGO);
            else
                pv_error("unknown modifier in key chord: %s", key);
            p = plus + 1;
            last = p;
        }
    }
    txkb_keysym_t sym = resolve_key_token(last);
    if (sym == TXKB_KEY_NoSymbol) pv_error("unknown keysym: %s", last);
    uint32_t code = 0;
    bool need_shift = false;
    if (!find_keycode_for_sym(km, sym, &code, &need_shift)) {
        txkb_keysym_t lower = txkb_keysym_to_lower(sym);
        if (lower != sym && find_keycode_for_sym(km, lower, &code, &need_shift))
            need_shift = true;
        else
            pv_error("keysym not present in active keymap: %s", last);
    }
    if (need_shift) mod_mask |= shift_mask;
    ai_send_key(s->ai_seat, code, mod_mask);
}

static void ai_text(struct tomoe *s, struct seat_client *c, const char *text) {
    if (wl_list_empty(&c->keyboards))
        pv_error("window has no keyboard on seat-ai.");
    struct keymap_slot *slot = input_logical_keymap(s);
    if (!slot || !slot->keymap) pv_error("no active keyboard keymap.");
    struct txkb_keymap *km = slot->keymap;
    uint32_t shift_mask = mod_mask_for(km, TXKB_MOD_NAME_SHIFT);
    if (!text) pv_error("agent_text requires text.");
    const char *cursor = text;
    uint32_t cp = 0;
    while (next_utf8(&cursor, &cp)) {
        if (!cp) continue;
        txkb_keysym_t sym;
        if (cp == '\n' || cp == '\r') sym = TXKB_KEY_Return;
        else if (cp == '\t') sym = txkb_keysym_from_name("Tab", TXKB_KEYSYM_NO_FLAGS);
        else sym = txkb_utf32_to_keysym(cp);
        if (sym == TXKB_KEY_NoSymbol) continue;
        uint32_t code = 0;
        bool need_shift = false;
        if (!find_keycode_for_sym(km, sym, &code, &need_shift)) continue;
        ai_send_key(s->ai_seat, code, need_shift ? shift_mask : 0);
    }
}

pv agent_ai_focus_pv(struct tomoe *s, uint32_t window_id, double x, double y,
        const char *session) {
    struct surface *surface = ai_require(s, window_id, session);
    ai_focus_keyboard(s, window_id, surface, session);
    ai_focus_pointer(s, window_id, surface, session, x, y);
    wl_display_flush_clients(s->display);
    pv out = pv_nil();
    out = put(out, "ok", pv_bool(true));
    out = put(out, "window", pv_uint(window_id));
    out = put(out, "action", pv_cstring("focus"));
    out = put(out, "session", pv_cstring(session));
    return pv_nreverse(out);
}

pv agent_ai_key_pv(struct tomoe *s, uint32_t window_id, const char *key,
        const char *session) {
    struct surface *surface = ai_require(s, window_id, session);
    struct seat_client *c = seat_client_for(s->ai_seat, surface_client(surface));
    if (wl_list_empty(&c->keyboards))
        pv_error("window %u has no keyboard on seat-ai.", window_id);
    ai_focus_keyboard(s, window_id, surface, session);
    ai_key_chord(s, c, key);
    wl_display_flush_clients(s->display);
    pv out = pv_nil();
    out = put(out, "ok", pv_bool(true));
    out = put(out, "window", pv_uint(window_id));
    out = put(out, "action", pv_cstring("key"));
    out = put(out, "session", pv_cstring(session));
    return pv_nreverse(out);
}

pv agent_ai_text_pv(struct tomoe *s, uint32_t window_id, const char *text,
        const char *session) {
    struct surface *surface = ai_require(s, window_id, session);
    struct seat_client *c = seat_client_for(s->ai_seat, surface_client(surface));
    if (wl_list_empty(&c->keyboards))
        pv_error("window %u has no keyboard on seat-ai.", window_id);
    ai_focus_keyboard(s, window_id, surface, session);
    ai_text(s, c, text);
    wl_display_flush_clients(s->display);
    pv out = pv_nil();
    out = put(out, "ok", pv_bool(true));
    out = put(out, "window", pv_uint(window_id));
    out = put(out, "action", pv_cstring("text"));
    out = put(out, "session", pv_cstring(session));
    return pv_nreverse(out);
}

pv agent_ai_click_pv(struct tomoe *s, uint32_t window_id, double x, double y,
        const char *button, int count, const char *session) {
    struct surface *surface = ai_require(s, window_id, session);
    struct seat_client *c = seat_client_for(s->ai_seat, surface_client(surface));
    if (wl_list_empty(&c->pointers))
        pv_error("window %u has no pointer on seat-ai.", window_id);
    ai_focus_keyboard(s, window_id, surface, session);
    ai_focus_pointer(s, window_id, surface, session, x, y);
    uint32_t code = parse_button(button);
    int clicks = count > 0 ? count : 1;
    if (clicks > 4) clicks = 4;
    uint32_t now = agent_now_ms();
    for (int i = 0; i < clicks; i++) {
        uint32_t t0 = now + (uint32_t)(i * 2);
        uint32_t t1 = t0 + 1;
        seat_pointer_send_button(s->ai_seat, t0, code, WL_POINTER_BUTTON_STATE_PRESSED);
        seat_pointer_send_frame(s->ai_seat);
        seat_pointer_send_button(s->ai_seat, t1, code, WL_POINTER_BUTTON_STATE_RELEASED);
        seat_pointer_send_frame(s->ai_seat);
    }
    wl_display_flush_clients(s->display);
    pv out = pv_nil();
    out = put(out, "ok", pv_bool(true));
    out = put(out, "window", pv_uint(window_id));
    out = put(out, "action", pv_cstring("click"));
    out = put(out, "session", pv_cstring(session));
    return pv_nreverse(out);
}

pv agent_ai_status_pv(struct tomoe *s) {
    pv out = pv_nil();
    out = put(out, "window", pv_uint(s ? s->agent.ai_window : 0));
    out = put(out, "session", pv_cstring(s ? s->agent.ai_session : ""));
    out = put(out, "keyboard", pv_bool(s && s->ai_seat &&
        s->ai_seat->keyboard_state.focused_surface != NULL));
    out = put(out, "pointer", pv_bool(s && s->ai_seat &&
        s->ai_seat->pointer_state.focused_surface != NULL));
    return pv_nreverse(out);
}

static void agent_swizzle(uint8_t *pixels, int width, int height, size_t stride) {
    for (int y = 0; y < height; y++) {
        uint8_t *row = pixels + (size_t)y * stride;
        for (int x = 0; x < width; x++) {
            uint8_t *p = row + (size_t)x * 4;
            uint32_t value = ((uint32_t)p[3] << 24) | ((uint32_t)p[0] << 16) |
                ((uint32_t)p[1] << 8) | (uint32_t)p[2];
            memcpy(p, &value, sizeof(value));
        }
    }
}

static void agent_downscale(const uint8_t *src, int sw, int sh, size_t sstride,
        uint8_t *dst, int dw, int dh) {
    size_t dstride = (size_t)dw * 4;
    for (int y = 0; y < dh; y++) {
        int y0 = (int)((int64_t)y * sh / dh);
        int y1 = (int)((int64_t)(y + 1) * sh / dh);
        if (y1 <= y0) y1 = y0 + 1;
        if (y1 > sh) y1 = sh;
        for (int x = 0; x < dw; x++) {
            int x0 = (int)((int64_t)x * sw / dw);
            int x1 = (int)((int64_t)(x + 1) * sw / dw);
            if (x1 <= x0) x1 = x0 + 1;
            if (x1 > sw) x1 = sw;
            uint32_t sum[4] = { 0, 0, 0, 0 };
            uint32_t n = 0;
            for (int sy = y0; sy < y1; sy++) {
                const uint8_t *row = src + (size_t)sy * sstride;
                for (int sx = x0; sx < x1; sx++) {
                    const uint8_t *p = row + (size_t)sx * 4;
                    sum[0] += p[0]; sum[1] += p[1]; sum[2] += p[2]; sum[3] += p[3];
                    n++;
                }
            }
            uint8_t *out = dst + (size_t)y * dstride + (size_t)x * 4;
            for (int c = 0; c < 4; c++) out[c] = n ? (uint8_t)((sum[c] + n / 2) / n) : 0;
        }
    }
}

pv agent_capture_pv(struct tomoe *s, uint32_t window_id, const char *path, int max_dim,
        const int crop[4]) {
    if (lock_shields_input(s)) pv_error("session is locked.");
    if (!window_id) pv_error("window id is required.");
    struct window *w = find_window(s, window_id);
    struct surface *surface = w ? surface_of(w) : NULL;
    if (!w || !surface) pv_error("window_gone: window %u is not mapped.", window_id);
    int full_width = 0, full_height = 0;
    if (!window_capture_size(s, window_id, &full_width, &full_height) ||
            full_width < 1 || full_height < 1)
        pv_error("window %u has no capturable buffer.", window_id);
    int crop_x = 0, crop_y = 0;
    int width = full_width, height = full_height;
    if (crop) {
        int64_t nx0 = crop[0] < 0 ? 0 : crop[0] > 1000 ? 1000 : crop[0];
        int64_t ny0 = crop[1] < 0 ? 0 : crop[1] > 1000 ? 1000 : crop[1];
        int64_t nx1 = (int64_t)crop[0] + crop[2];
        int64_t ny1 = (int64_t)crop[1] + crop[3];
        if (nx1 < 0) nx1 = 0;
        if (nx1 > 1000) nx1 = 1000;
        if (ny1 < 0) ny1 = 0;
        if (ny1 > 1000) ny1 = 1000;
        int64_t x0 = (nx0 * (int64_t)full_width + 500) / 1000;
        int64_t y0 = (ny0 * (int64_t)full_height + 500) / 1000;
        int64_t x1 = (nx1 * (int64_t)full_width + 500) / 1000;
        int64_t y1 = (ny1 * (int64_t)full_height + 500) / 1000;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x0 > full_width) x0 = full_width;
        if (y0 > full_height) y0 = full_height;
        if (x1 > full_width) x1 = full_width;
        if (y1 > full_height) y1 = full_height;
        if (x1 <= x0 || y1 <= y0) pv_error("window %u crop is empty.", window_id);
        crop_x = (int)x0;
        crop_y = (int)y0;
        width = (int)(x1 - x0);
        height = (int)(y1 - y0);
    }
    if ((uint64_t)width > UINT32_MAX / 4u ||
            (uint64_t)height > SIZE_MAX / ((uint64_t)width * 4u))
        pv_error("window %u is too large to capture.", window_id);
    const struct format *format = format_set_get(render_formats(s->renderer),
        DRM_FORMAT_ARGB8888);
    if (!format || !format->len)
        format = format_set_get(render_formats(s->renderer), DRM_FORMAT_XRGB8888);
    if (!format || !format->len) pv_error("no render format for capture.");
    struct buffer *buffer = render_allocate(s->renderer, width, height, format);
    if (!buffer) pv_error("failed to allocate capture buffer.");
    bool rendered = render_window_buffer_rect(s, window_id, buffer, false, NULL,
        (struct box){ crop_x, crop_y, width, height });
    struct texture *texture = rendered ? texture_from_buffer(s->renderer, buffer) : NULL;
    uint32_t stride = (uint32_t)width * 4u;
    uint8_t *pixels = texture ? malloc((size_t)stride * (size_t)height) : NULL;
    bool ok = pixels && texture_read_pixels(texture, &(struct read_options){
        .data = pixels,
        .format = DRM_FORMAT_ABGR8888,
        .stride = stride,
        .src_box = { 0, 0, width, height }
    });
    if (texture) texture_destroy(texture);
    buffer_drop(buffer);
    if (!ok) {
        free(pixels);
        pv_error("failed to read pixels for window %u.", window_id);
    }
    int out_width = width, out_height = height;
    uint8_t *out_pixels = pixels;
    if (max_dim > 0 && (width > max_dim || height > max_dim)) {
        if (width >= height) {
            out_width = max_dim;
            out_height = (int)(((int64_t)height * max_dim + width / 2) / width);
        } else {
            out_height = max_dim;
            out_width = (int)(((int64_t)width * max_dim + height / 2) / height);
        }
        if (out_width < 1) out_width = 1;
        if (out_height < 1) out_height = 1;
        size_t out_stride = (size_t)out_width * 4;
        uint8_t *scaled = malloc(out_stride * (size_t)out_height);
        if (!scaled) {
            free(pixels);
            pv_error("out of memory.");
        }
        agent_downscale(pixels, width, height, (size_t)stride, scaled, out_width, out_height);
        free(pixels);
        out_pixels = scaled;
    }
    size_t out_stride = (size_t)out_width * 4;
    agent_swizzle(out_pixels, out_width, out_height, out_stride);
    unsigned char *encoded = NULL;
    size_t encoded_len = 0;
    bool encoded_ok = tomoe_png_encode(out_pixels, (uint32_t)out_width, (uint32_t)out_height,
        out_stride, &encoded, &encoded_len) == PNG_OK;
    free(out_pixels);
    if (!encoded_ok) {
        free(encoded);
        pv_error("failed to encode PNG for window %u.", window_id);
    }
    char *owned_path = NULL;
    const char *out_path = path;
    if (!out_path || !*out_path) {
        const char *runtime = getenv("XDG_RUNTIME_DIR");
        if (!runtime || !*runtime) runtime = "/tmp";
        s->agent.capture_seq++;
        if (asprintf(&owned_path, "%s/tomoe-capture-%d-%u-%u.png", runtime, (int)getpid(),
                window_id, s->agent.capture_seq) < 0) {
            free(encoded);
            pv_error("out of memory.");
        }
        out_path = owned_path;
    }
    int fd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    bool written = fd >= 0;
    size_t offset = 0;
    while (written && offset < encoded_len) {
        ssize_t n = write(fd, encoded + offset, encoded_len - offset);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            written = false;
        } else {
            offset += (size_t)n;
        }
    }
    if (fd >= 0 && close(fd)) written = false;
    free(encoded);
    if (!written) {
        int err = errno;
        char message[512];
        snprintf(message, sizeof(message), "cannot write %s: %s", out_path, strerror(err));
        free(owned_path);
        pv_error("%s", message);
    }
    int lw = surface->current.width > 0 ? surface->current.width : full_width;
    int lh = surface->current.height > 0 ? surface->current.height : full_height;
    pv out = pv_nil();
    out = put(out, "path", pv_cstring(out_path));
    out = put(out, "window", pv_uint(window_id));
    out = put(out, "width", pv_int(out_width));
    out = put(out, "height", pv_int(out_height));
    out = put(out, "logical-width", pv_int(lw));
    out = put(out, "logical-height", pv_int(lh));
    free(owned_path);
    return pv_nreverse(out);
}
