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

static void agent_ptr_destroyed(struct wl_listener *listener, void *data) {
    struct tomoe *s = wl_container_of(listener, s, agent.ptr_destroy);
    detach(listener);
    s->agent.ptr_surface = NULL;
}

static void agent_kbd_destroyed(struct wl_listener *listener, void *data) {
    struct tomoe *s = wl_container_of(listener, s, agent.kbd_destroy);
    detach(listener);
    s->agent.kbd_surface = NULL;
}

static void agent_clear_ptr(struct tomoe *s, bool send_leave) {
    struct surface *old = s->agent.ptr_surface;
    if (!old) return;
    detach(&s->agent.ptr_destroy);
    s->agent.ptr_surface = NULL;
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

static void agent_clear_kbd(struct tomoe *s, bool send_leave) {
    struct surface *old = s->agent.kbd_surface;
    if (!old) return;
    detach(&s->agent.kbd_destroy);
    s->agent.kbd_surface = NULL;
    if (!send_leave || !s->seat || s->seat->keyboard_state.focused_surface == old) return;
    struct wl_client *client = surface_client(old);
    struct seat_client *c = client ? seat_client_for(s->seat, client) : NULL;
    if (!c) return;
    uint32_t serial = wl_display_next_serial(s->display);
    struct wl_resource *resource;
    wl_resource_for_each(resource, &c->keyboards)
        wl_keyboard_send_leave(resource, serial, old->resource);
}

static void agent_emit(struct tomoe *s, uint32_t window_id, bool active,
        bool supervised, bool pointer_valid, double x, double y,
        const char *kind, const char *action, const char *detail) {
    if (!s) return;
    struct tomoe_event *event = policy_event_push(s, EV_AGENT);
    if (!event) return;
    event->id = window_id;
    event->state = (active ? 1u : 0u) | (supervised ? 2u : 0u) | (pointer_valid ? 4u : 0u);
    event->keycode = ++s->agent.seq;
    event->fx = x;
    event->fy = y;
    event->delta = shader_clock_now(s, animation_now());
    event->str[0] = policy_event_cstring(s, kind ? kind : "unlease");
    event->str[1] = policy_event_cstring(s, action ? action : "");
    event->str[2] = policy_event_cstring(s, detail ? detail : "");
}

static void agent_reset(struct tomoe *s) {
    agent_clear_ptr(s, true);
    agent_clear_kbd(s, true);
    s->agent.active = false;
    s->agent.supervised = false;
    s->agent.paused = false;
    s->agent.window_id = 0;
    s->agent.pointer_valid = false;
    s->agent.pointer_x = 0;
    s->agent.pointer_y = 0;
}

static void agent_set_paused(struct tomoe *s, bool paused, const char *reason) {
    if (!s || !s->agent.active || s->agent.paused == paused) return;
    s->agent.paused = paused;
    if (paused) {
        agent_clear_ptr(s, true);
        agent_clear_kbd(s, true);
    }
    agent_emit(s, s->agent.window_id, true, s->agent.supervised,
        s->agent.pointer_valid, s->agent.pointer_x, s->agent.pointer_y,
        paused ? (reason ? reason : "pause") : "resume", "", "");
}

void agent_unlease_reason(struct tomoe *s, const char *reason) {
    if (!s) return;
    bool was_active = s->agent.active;
    uint32_t old_id = s->agent.window_id;
    bool old_sup = s->agent.supervised;
    agent_reset(s);
    if (was_active)
        agent_emit(s, old_id, false, old_sup, false, 0, 0, reason ? reason : "unlease", "", "");
}

void agent_unlease(struct tomoe *s) {
    agent_unlease_reason(s, "unlease");
}

void agent_window_gone(struct tomoe *s, uint32_t id) {
    if (s && s->agent.active && s->agent.window_id == id) agent_unlease_reason(s, "gone");
}

void agent_human_input(struct tomoe *s) {
    if (s && s->agent.active && s->agent.supervised) agent_set_paused(s, true, "human");
}

void agent_before_human_pointer(struct tomoe *s, struct surface *surface) {
    if (!s || !s->agent.ptr_surface || !surface) return;
    if (surface_client(s->agent.ptr_surface) == surface_client(surface))
        agent_clear_ptr(s, true);
}

void agent_before_human_keyboard(struct tomoe *s, struct surface *surface) {
    if (!s || !s->agent.active || !surface) return;
    struct wl_client *target_client = surface_client(surface);
    struct window *w = find_window(s, s->agent.window_id);
    struct surface *leased = w ? surface_of(w) : NULL;
    struct wl_client *leased_client = leased ? surface_client(leased) : NULL;
    bool same_client = (leased_client && leased_client == target_client) ||
        (s->agent.kbd_surface && surface_client(s->agent.kbd_surface) == target_client);
    if (same_client) {
        agent_clear_kbd(s, true);
        agent_set_paused(s, true, "human");
    } else if (s->agent.paused) {
        agent_set_paused(s, false, "resume");
    }
}

void agent_client_gone(struct tomoe *s, struct wl_client *client) {
    if (!s || !client) return;
    if (s->agent.ptr_surface && surface_client(s->agent.ptr_surface) == client)
        agent_clear_ptr(s, false);
    if (s->agent.kbd_surface && surface_client(s->agent.kbd_surface) == client)
        agent_clear_kbd(s, false);
}

static pv lease_report(struct tomoe *s) {
    pv list = pv_nil();
    list = put(list, "active", pv_bool(s->agent.active));
    list = put(list, "window", pv_uint(s->agent.active ? s->agent.window_id : 0));
    list = put(list, "supervised", pv_bool(s->agent.active && s->agent.supervised));
    list = put(list, "paused", pv_bool(s->agent.active && s->agent.paused));
    list = put(list, "mode", pv_cstring(!s->agent.active ? "none" :
        (s->agent.supervised ? "supervised" : "background")));
    return pv_nreverse(list);
}

pv agent_status_pv(struct tomoe *s) {
    return lease_report(s);
}

pv agent_unlease_pv(struct tomoe *s) {
    agent_unlease(s);
    return lease_report(s);
}

pv agent_lease_pv(struct tomoe *s, uint32_t window_id, bool supervised) {
    if (lock_shields_input(s)) pv_error("session is locked.");
    if (!window_id) pv_error("window id is required.");
    struct window *w = find_window(s, window_id);
    struct surface *surface = w ? surface_of(w) : NULL;
    if (!w || !surface || !surface->resource) pv_error("window %u is not mapped.", window_id);
    if (!supervised) {
        if (s->focused == window_id)
            pv_error("window %u is focused by the human; pass supervised to work in it.", window_id);
        struct wl_client *human_kbd = surface_client(s->seat->keyboard_state.focused_surface);
        if (human_kbd && human_kbd == surface_client(surface))
            pv_error("window %u shares a client with the human-focused window; pass supervised.",
                window_id);
    }
    agent_reset(s);
    s->agent.active = true;
    s->agent.supervised = supervised;
    s->agent.window_id = window_id;
    agent_emit(s, window_id, true, supervised, false, 0, 0, "lease", "", "");
    return lease_report(s);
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

static void bg_pointer_enter_or_move(struct tomoe *s, struct seat_client *c,
        struct surface *surface, double x, double y, uint32_t now) {
    wl_fixed_t fx = wl_fixed_from_double(x);
    wl_fixed_t fy = wl_fixed_from_double(y);
    struct wl_resource *resource;
    if (s->agent.ptr_surface != surface) {
        agent_clear_ptr(s, true);
        uint32_t serial = wl_display_next_serial(s->display);
        wl_resource_for_each(resource, &c->pointers) {
            wl_pointer_send_enter(resource, serial, surface->resource, fx, fy);
            send_ptr_frame_res(resource);
        }
        listen(&s->agent.ptr_destroy, &surface->events.destroy, agent_ptr_destroyed);
        s->agent.ptr_surface = surface;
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

static void bg_keyboard_enter(struct tomoe *s, struct seat_client *c, struct surface *surface) {
    if (s->agent.kbd_surface == surface) return;
    agent_clear_kbd(s, true);
    struct wl_array empty = { 0 };
    uint32_t serial = wl_display_next_serial(s->display);
    struct wl_resource *resource;
    wl_resource_for_each(resource, &c->keyboards)
        wl_keyboard_send_enter(resource, serial, surface->resource, &empty);
    listen(&s->agent.kbd_destroy, &surface->events.destroy, agent_kbd_destroyed);
    s->agent.kbd_surface = surface;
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

static void send_key_event(struct tomoe *s, struct seat_client *c, struct surface *surface,
        bool supervised, uint32_t evdev_code, uint32_t mod_mask) {
    uint32_t now = agent_now_ms();
    if (supervised) {
        struct keyboard_modifiers mods = { .depressed = mod_mask };
        struct keyboard_modifiers zero = { 0 };
        seat_keyboard_enter(s->seat, surface, NULL, 0, &mods);
        seat_keyboard_send_modifiers(s->seat, &mods);
        seat_keyboard_send_key(s->seat, now, evdev_code, WL_KEYBOARD_KEY_STATE_PRESSED);
        seat_keyboard_send_key(s->seat, now + 1, evdev_code, WL_KEYBOARD_KEY_STATE_RELEASED);
        if (mod_mask) seat_keyboard_send_modifiers(s->seat, &zero);
    } else {
        bg_keyboard_enter(s, c, surface);
        bg_keyboard_mods(s, c, mod_mask);
        bg_keyboard_key(s, c, now, evdev_code, WL_KEYBOARD_KEY_STATE_PRESSED);
        bg_keyboard_key(s, c, now + 1, evdev_code, WL_KEYBOARD_KEY_STATE_RELEASED);
        if (mod_mask) bg_keyboard_mods(s, c, 0);
    }
}

pv agent_act_pv(struct tomoe *s, uint32_t window_id, const char *action,
        double x, double y, double dx, double dy, const char *button,
        int count, const char *text, const char *key) {
    if (lock_shields_input(s)) pv_error("session is locked.");
    if (!s->agent.active || s->agent.window_id != window_id)
        pv_error("window %u is not leased.", window_id);
    struct window *w = find_window(s, window_id);
    struct surface *surface = w ? surface_of(w) : NULL;
    if (!w || !surface || !surface->resource) {
        agent_unlease_reason(s, "gone");
        pv_error("window %u is no longer mapped.", window_id);
    }
    struct wl_client *client = surface_client(surface);
    struct seat_client *c = seat_client_for(s->seat, client);
    if (!c) pv_error("window %u has no seat binding.", window_id);

    bool is_pointer = !strcmp(action, "move") || !strcmp(action, "click") ||
        !strcmp(action, "double_click") || !strcmp(action, "scroll") ||
        !strcmp(action, "drag");
    bool is_keyboard = !strcmp(action, "key") || !strcmp(action, "type");
    if (!is_pointer && !is_keyboard) pv_error("unknown action: %s", action);

    bool supervised = s->agent.supervised;
    bool human_on_client = s->focused == window_id ||
        surface_client(s->seat->keyboard_state.focused_surface) == client;
    if (!supervised && human_on_client) {
        agent_set_paused(s, true, "human");
        pv_error("lease on window %u is paused while human is active.", window_id);
    }
    if (s->agent.paused) {
        if (!supervised && human_on_client)
            pv_error("lease on window %u is paused while human is active.", window_id);
        agent_set_paused(s, false, "resume");
    }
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
            bg_pointer_enter_or_move(s, c, surface, x, y, now);
        }
        s->agent.pointer_valid = true;
        s->agent.pointer_x = x;
        s->agent.pointer_y = y;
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
                    bg_pointer_enter_or_move(s, c, surface, px, py, now + (uint32_t)i);
                }
                bg_pointer_button(s, c, now + (uint32_t)(steps + 1), code,
                    WL_POINTER_BUTTON_STATE_RELEASED);
            }
            s->agent.pointer_x = dx;
            s->agent.pointer_y = dy;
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
            send_key_event(s, c, surface, supervised, code, mod_mask);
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
                send_key_event(s, c, surface, supervised, code, need_shift ? shift_mask : 0);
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
    agent_emit(s, window_id, true, supervised, s->agent.pointer_valid,
        s->agent.pointer_x, s->agent.pointer_y, "act", action, detail);
    wl_display_flush_clients(s->display);
    pv out = pv_nil();
    out = put(out, "ok", pv_bool(true));
    out = put(out, "window", pv_uint(window_id));
    out = put(out, "action", pv_cstring(action));
    out = put(out, "mode", pv_cstring(supervised ? "supervised" : "background"));
    return pv_nreverse(out);
}

pv agent_capture_pv(struct tomoe *s, uint32_t window_id, const char *path) {
    if (lock_shields_input(s)) pv_error("session is locked.");
    if (!window_id) pv_error("window id is required.");
    struct window *w = find_window(s, window_id);
    struct surface *surface = w ? surface_of(w) : NULL;
    if (!w || !surface) pv_error("window %u is not mapped.", window_id);
    int width = 0, height = 0;
    if (!window_capture_size(s, window_id, &width, &height) || width < 1 || height < 1)
        pv_error("window %u has no capturable buffer.", window_id);
    const struct format *format = format_set_get(render_formats(s->renderer),
        DRM_FORMAT_ARGB8888);
    if (!format || !format->len)
        format = format_set_get(render_formats(s->renderer), DRM_FORMAT_XRGB8888);
    if (!format || !format->len) pv_error("no render format for capture.");
    struct buffer *buffer = render_allocate(s->renderer, width, height, format);
    if (!buffer) pv_error("failed to allocate capture buffer.");
    bool rendered = render_window_buffer(s, window_id, buffer, false, NULL);
    struct texture *texture = rendered ? texture_from_buffer(s->renderer, buffer) : NULL;
    int stride = width * 4;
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
    for (size_t i = 0; i < (size_t)stride * (size_t)height; i += 4) {
        uint32_t value = ((uint32_t)pixels[i + 3] << 24) |
            ((uint32_t)pixels[i] << 16) |
            ((uint32_t)pixels[i + 1] << 8) |
            (uint32_t)pixels[i + 2];
        memcpy(pixels + i, &value, sizeof(value));
    }
    unsigned char *encoded = NULL;
    size_t encoded_len = 0;
    bool encoded_ok = tomoe_png_encode(pixels, (uint32_t)width, (uint32_t)height,
        (size_t)stride, &encoded, &encoded_len) == PNG_OK;
    free(pixels);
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
        if (asprintf(&owned_path, "%s/tomoe-capture-%u-%u.png", runtime, window_id,
                s->agent.capture_seq) < 0) {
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
        free(owned_path);
        pv_error("cannot write %s: %s", out_path, strerror(err));
    }
    int lw = surface->current.width > 0 ? surface->current.width : width;
    int lh = surface->current.height > 0 ? surface->current.height : height;
    pv out = pv_nil();
    out = put(out, "path", pv_cstring(out_path));
    out = put(out, "window", pv_uint(window_id));
    out = put(out, "width", pv_int(width));
    out = put(out, "height", pv_int(height));
    out = put(out, "logical-width", pv_int(lw));
    out = put(out, "logical-height", pv_int(lh));
    free(owned_path);
    return pv_nreverse(out);
}
