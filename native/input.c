#include "internal.h"
#include <sys/inotify.h>
#include "budget.h"
#include <fcntl.h>
#include <drm/drm_fourcc.h>
#include <sys/mman.h>
#include "ui.h"
#include <inttypes.h>
#include <unistd.h>

#define TOMOE_XKB_NAME_MAX 4096
#define TOMOE_XKB_NAMES_MAX (TOMOE_XKB_NAME_MAX * 5)
#define TOMOE_KEYCODE_COUNT 768

static void grab_repeat_cancel(struct tomoe *s);

struct keyboard_profile;

struct key_input {
    uint32_t time_msec, keycode, state;
};

struct binding {
    struct wl_list link;
    uint32_t modifiers, keysym;
    uint64_t source_id, id, order;
    uint32_t references;
    bool active, matched;
    struct binding *replacement;
    char *owner, *press, *release;
};
struct binding_latch {
    struct binding *binding;
    bool consumed;
};
struct keyboard {
    struct wl_list link;
    struct tomoe *server;
    struct input_device *device;
    struct wl_client *owner;
    struct keymap_slot xkb;
    uint64_t id;
    struct wl_listener destroy;
    bool pressed[TOMOE_KEYCODE_COUNT];
    struct binding_latch latches[TOMOE_KEYCODE_COUNT];
    struct txkb_state *shadow_state;
    struct keyboard_modifiers shadow_modifiers;
    txkb_mod_mask_t explicit_depressed;
};

struct logical_keyboard {
    struct keymap_slot xkb;
    struct txkb_state *projection_state;
};

struct keyboard_stage {
    struct keyboard *keyboard;
    bool logical;
    struct txkb_keymap *keymap;
    struct txkb_state *xkb_state;
    struct txkb_state *shadow_state;
    struct txkb_state *projection_state;
    uint64_t keymap_hash[2];
    size_t keymap_size;
    int keymap_fd;
    txkb_led_index_t led_indexes[LED_COUNT];
    txkb_mod_index_t mod_indexes[MODIFIER_COUNT];
    struct keyboard_modifiers modifiers, shadow_modifiers;
    uint32_t leds;
    bool reuse_keymap, keymap_changed, modifiers_changed, repeat_changed;
    struct txkb_keymap *old_keymap;
    struct txkb_state *old_xkb_state;
    struct txkb_state *old_shadow_state;
    struct txkb_state *old_projection_state;
    int old_keymap_fd;
};

struct keyboard_profile {
    struct txkb_keymap *keymap;
    struct keyboard_stage *stages;
    size_t stage_count;
    struct keyboard_stage logical;
    bool has_logical;
    int repeat_rate, repeat_delay;
};


static struct keyboard_modifiers keyboard_modifiers_from_state(
        struct txkb_state *state) {
    struct keyboard_modifiers modifiers = {0};
    if (!state) return modifiers;
    modifiers.depressed = txkb_state_serialize_mods(state,
        TXKB_STATE_MODS_DEPRESSED);
    modifiers.latched = txkb_state_serialize_mods(state,
        TXKB_STATE_MODS_LATCHED);
    modifiers.locked = txkb_state_serialize_mods(state,
        TXKB_STATE_MODS_LOCKED);
    modifiers.group = txkb_state_serialize_layout(state,
        TXKB_STATE_LAYOUT_EFFECTIVE);
    return modifiers;
}

static void keymap_hash_bytes(const char *data, size_t size, uint64_t out[2]) {
    uint64_t h0 = 14695981039346656037ull;
    uint64_t h1 = 0x9e3779b97f4a7c15ull;
    for (size_t i = 0; i < size; i++) {
        uint64_t b = (unsigned char)data[i];
        h0 = (h0 ^ b) * 1099511628211ull;
        h1 = (h1 ^ (b + i)) * 0xbf58476d1ce4e5b9ull;
        h1 ^= h1 >> 31;
    }
    out[0] = h0;
    out[1] = h1;
}

void keymap_slot_finish(struct keymap_slot *slot) {
    txkb_state_unref(slot->xkb_state);
    txkb_keymap_unref(slot->keymap);
    if (slot->keymap_fd >= 0) close(slot->keymap_fd);
    slot->xkb_state = NULL;
    slot->keymap = NULL;
    slot->keymap_hash[0] = 0;
    slot->keymap_hash[1] = 0;
    slot->keymap_size = 0;
    slot->keymap_fd = -1;
}

bool keymap_slot_set(struct keymap_slot *slot, struct txkb_keymap *keymap) {
    char *string = txkb_keymap_get_as_string(keymap, TXKB_KEYMAP_FORMAT_TEXT_V1);
    struct txkb_state *state = string ? txkb_state_new(keymap) : NULL;
    size_t size = string ? strlen(string) + 1 : 0;
    int fd = state ? memfd_create("tomoe-keymap", MFD_CLOEXEC | MFD_ALLOW_SEALING) : -1;
    if (fd < 0 || write(fd, string, size) != (ssize_t)size ||
            fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL)) {
        if (fd >= 0) close(fd);
        txkb_state_unref(state);
        free(string);
        return false;
    }
    uint64_t hash[2];
    keymap_hash_bytes(string, size, hash);
    free(string);
    keymap_slot_finish(slot);
    slot->keymap = txkb_keymap_ref(keymap);
    slot->xkb_state = state;
    slot->keymap_hash[0] = hash[0];
    slot->keymap_hash[1] = hash[1];
    slot->keymap_size = size;
    slot->keymap_fd = fd;
    static const char *const leds[LED_COUNT] = { TXKB_LED_NAME_NUM, TXKB_LED_NAME_CAPS,
        TXKB_LED_NAME_SCROLL };
    static const char *const mods[MODIFIER_COUNT] = { TXKB_MOD_NAME_SHIFT, TXKB_MOD_NAME_CAPS,
        TXKB_MOD_NAME_CTRL, TXKB_MOD_NAME_ALT, "Mod2", "Mod3", TXKB_MOD_NAME_LOGO, "Mod5" };
    for (int i = 0; i < LED_COUNT; i++)
        slot->led_indexes[i] = txkb_keymap_led_get_index(keymap, leds[i]);
    for (int i = 0; i < MODIFIER_COUNT; i++)
        slot->mod_indexes[i] = txkb_keymap_mod_get_index(keymap, mods[i]);
    slot->modifiers = keyboard_modifiers_from_state(state);
    return true;
}

uint32_t keymap_slot_modifiers(const struct keymap_slot *slot) {
    txkb_mod_mask_t mask = slot->modifiers.depressed | slot->modifiers.latched |
        slot->modifiers.locked;
    uint32_t modifiers = 0;
    for (int i = 0; i < MODIFIER_COUNT; i++)
        if (slot->mod_indexes[i] != TXKB_MOD_INVALID && (mask & (1u << slot->mod_indexes[i])))
            modifiers |= 1u << i;
    return modifiers;
}

static bool keyboard_modifiers_equal(
        const struct keyboard_modifiers *left,
        const struct keyboard_modifiers *right) {
    return left->depressed == right->depressed &&
        left->latched == right->latched && left->locked == right->locked &&
        left->group == right->group;
}

static uint32_t keyboard_leds_from_state(struct txkb_state *state,
        const txkb_led_index_t *indexes) {
    if (!state) return 0;
    uint32_t leds = 0;
    for (uint32_t i = 0; i < LED_COUNT; i++)
        if (txkb_state_led_index_is_active(state, indexes[i]) == 1)
            leds |= 1u << i;
    return leds;
}

static uint32_t keyboard_leds(const struct keymap_slot *keyboard) {
    return keyboard_leds_from_state(keyboard->xkb_state,
        keyboard->led_indexes);
}

static bool keyboard_has_pressed(struct tomoe *s,
        const struct keyboard *ignore, uint32_t keycode) {
    if (!s || keycode >= TOMOE_KEYCODE_COUNT) return false;
    struct wl_client *owner = ignore ? ignore->owner : NULL;
    struct keyboard *keyboard;
    wl_list_for_each(keyboard, &s->keyboards, link) {
        if (keyboard != ignore && keyboard->owner == owner && keyboard->pressed[keycode]) return true;
    }
    return false;
}

static void keyboard_replay_state(const bool *pressed,
        struct txkb_state *state) {
    if (!state || !pressed) return;
    for (size_t code = 0; code < TOMOE_KEYCODE_COUNT; code++)
        if (pressed[code])
            txkb_state_update_key(state, (txkb_keycode_t)code + 8,
                TXKB_KEY_DOWN);
}

static void keyboard_replay_global(struct tomoe *s,
        struct txkb_state *state) {
    if (!s || !state) return;
    for (size_t code = 0; code < TOMOE_KEYCODE_COUNT; code++)
        if (keyboard_has_pressed(s, NULL, (uint32_t)code))
            txkb_state_update_key(state, (txkb_keycode_t)code + 8,
                TXKB_KEY_DOWN);
}

static void keyboard_set_state_modifiers(struct keymap_slot *keyboard) {
    keyboard->modifiers = keyboard_modifiers_from_state(keyboard->xkb_state);
}

static void keyboard_shadow_refresh(struct keyboard *keyboard) {
    if (!keyboard || !keyboard->shadow_state) return;
    keyboard->shadow_modifiers = keyboard_modifiers_from_state(
        keyboard->shadow_state);
    keyboard->shadow_modifiers.depressed |= keyboard->explicit_depressed;
}

static void keyboard_stage_release(struct keyboard_stage *stage) {
    if (!stage) return;
    txkb_keymap_unref(stage->keymap);
    txkb_state_unref(stage->xkb_state);
    txkb_state_unref(stage->shadow_state);
    txkb_state_unref(stage->projection_state);
    if (stage->keymap_fd >= 0) close(stage->keymap_fd);
    stage->keymap = NULL;
    stage->xkb_state = NULL;
    stage->shadow_state = NULL;
    stage->projection_state = NULL;
    stage->keymap_hash[0] = 0;
    stage->keymap_hash[1] = 0;
    stage->keymap_size = 0;
    stage->keymap_fd = -1;
}

static void keyboard_stage_release_old(struct keyboard_stage *stage) {
    if (!stage) return;
    txkb_keymap_unref(stage->old_keymap);
    txkb_state_unref(stage->old_xkb_state);
    txkb_state_unref(stage->old_shadow_state);
    txkb_state_unref(stage->old_projection_state);
    if (stage->old_keymap_fd >= 0) close(stage->old_keymap_fd);
    stage->old_keymap = NULL;
    stage->old_xkb_state = NULL;
    stage->old_shadow_state = NULL;
    stage->old_projection_state = NULL;
    stage->old_keymap_fd = -1;
}

void keyboard_profile_finish(struct keyboard_profile *profile) {
    if (!profile) return;
    keyboard_stage_release(&profile->logical);
    keyboard_stage_release_old(&profile->logical);
    for (size_t i = 0; i < profile->stage_count; i++) {
        keyboard_stage_release(&profile->stages[i]);
        keyboard_stage_release_old(&profile->stages[i]);
    }
    free(profile->stages);
    txkb_keymap_unref(profile->keymap);
    free(profile);
}

static void logical_refresh(struct tomoe *s, bool notify) {
    if (!s || !s->logical_keyboard) return;
    struct logical_keyboard *logical = s->logical_keyboard;
    if (!logical->xkb.xkb_state || !logical->projection_state) return;

    struct keyboard_modifiers old = logical->xkb.modifiers;
    struct keyboard_modifiers server = keyboard_modifiers_from_state(
        logical->xkb.xkb_state);
    txkb_mod_mask_t depressed = server.depressed;
    struct keyboard *keyboard;
    wl_list_for_each(keyboard, &s->keyboards, link)
        depressed |= keyboard->explicit_depressed;

    txkb_state_update_mask(logical->projection_state, depressed,
        server.latched, server.locked, 0, 0, server.group);
    logical->xkb.modifiers = keyboard_modifiers_from_state(
        logical->projection_state);
    uint32_t leds = keyboard_leds_from_state(logical->projection_state,
        logical->xkb.led_indexes);
    if (logical->xkb.leds != leds) logical->xkb.leds = leds;

    wl_list_for_each(keyboard, &s->keyboards, link)
        if (keyboard->xkb.leds != leds) {
            keyboard->xkb.leds = leds;
            input_device_leds(keyboard->device, leds);
        }

    if (notify && !keyboard_modifiers_equal(&old, &logical->xkb.modifiers) &&
            seat_get_keyboard(s->seat) == &logical->xkb)
        seat_keyboard_notify_modifiers(s->seat, &logical->xkb.modifiers);
}

void keyboard_sync_leds(struct tomoe *s) {
    if (!s || !s->logical_keyboard || s->stopping) return;
    struct keyboard *keyboard;
    uint32_t leds = s->logical_keyboard->xkb.leds;
    wl_list_for_each(keyboard, &s->keyboards, link) {
        if (keyboard->xkb.leds == leds) continue;
        keyboard->xkb.leds = leds;
        input_device_leds(keyboard->device, leds);
    }
}

static void logical_key_transition(struct tomoe *s, uint32_t keycode,
        enum wl_keyboard_key_state state) {
    if (!s || !s->logical_keyboard || keycode >= TOMOE_KEYCODE_COUNT) return;
    struct logical_keyboard *logical = s->logical_keyboard;
    txkb_keycode_t xkb_code = (txkb_keycode_t)keycode + 8;
    enum txkb_key_direction direction =
        state == WL_KEYBOARD_KEY_STATE_PRESSED ? TXKB_KEY_DOWN : TXKB_KEY_UP;
    txkb_state_update_key(logical->xkb.xkb_state, xkb_code, direction);
    logical_refresh(s, true);
}

static bool xkb_names_bounded(const char *rules, const char *model,
        const char *layout, const char *variant, const char *options) {
    const char *names[] = {rules, model, layout, variant, options};
    size_t total = 0;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (!names[i]) continue;
        size_t length = strnlen(names[i], TOMOE_XKB_NAME_MAX + 1);
        if (length > TOMOE_XKB_NAME_MAX ||
                total > TOMOE_XKB_NAMES_MAX - length - 1) return false;
        total += length + 1;
    }
    return true;
}

static void keyboard_stage_take(struct keyboard_stage *stage,
        struct keymap_slot *detached) {
    stage->keymap = detached->keymap;
    stage->xkb_state = detached->xkb_state;
    stage->keymap_hash[0] = detached->keymap_hash[0];
    stage->keymap_hash[1] = detached->keymap_hash[1];
    stage->keymap_size = detached->keymap_size;
    stage->keymap_fd = detached->keymap_fd;
    memcpy(stage->led_indexes, detached->led_indexes,
        sizeof(stage->led_indexes));
    memcpy(stage->mod_indexes, detached->mod_indexes,
        sizeof(stage->mod_indexes));
    stage->modifiers = detached->modifiers;
    detached->keymap = NULL;
    detached->xkb_state = NULL;
    detached->keymap_hash[0] = 0;
    detached->keymap_hash[1] = 0;
    detached->keymap_size = 0;
    detached->keymap_fd = -1;
}

static bool keyboard_stage_prepare_physical(struct keyboard_profile *profile,
        struct keyboard_stage *stage, struct keyboard *keyboard) {
    struct keymap_slot detached = { .keymap_fd = -1 };
    if (!keymap_slot_set(&detached, profile->keymap)) return false;
    keyboard_replay_state(keyboard->pressed, detached.xkb_state);
    keyboard_set_state_modifiers(&detached);
    stage->shadow_state = txkb_state_new(profile->keymap);
    if (!stage->shadow_state) {
        keymap_slot_finish(&detached);
        return false;
    }
    keyboard_replay_state(keyboard->pressed, stage->shadow_state);
    stage->shadow_modifiers = keyboard_modifiers_from_state(
        stage->shadow_state);
    stage->leds = keyboard_leds(&detached);
    keyboard_stage_take(stage, &detached);
    keymap_slot_finish(&detached);
    return true;
}

static bool keyboard_stage_prepare_logical(struct tomoe *s,
        struct keyboard_profile *profile, struct keyboard_stage *stage) {
    struct keymap_slot detached = { .keymap_fd = -1 };
    if (!keymap_slot_set(&detached, profile->keymap)) return false;
    keyboard_replay_global(s, detached.xkb_state);
    keyboard_set_state_modifiers(&detached);
    stage->projection_state = txkb_state_new(profile->keymap);
    if (!stage->projection_state) {
        keymap_slot_finish(&detached);
        return false;
    }
    txkb_state_update_mask(stage->projection_state,
        detached.modifiers.depressed, detached.modifiers.latched,
        detached.modifiers.locked, 0, 0, detached.modifiers.group);
    stage->modifiers = keyboard_modifiers_from_state(stage->projection_state);
    stage->leds = keyboard_leds_from_state(stage->projection_state,
        detached.led_indexes);
    keyboard_stage_take(stage, &detached);
    keymap_slot_finish(&detached);
    return true;
}

static struct keyboard_profile *keyboard_profile_prepare(struct tomoe *s,
        const char *rules, const char *model, const char *layout,
        const char *variant, const char *options, int repeat_rate,
        int repeat_delay) {
    if (!xkb_names_bounded(rules, model, layout, variant, options) ||
            repeat_rate < 0 || repeat_delay < 0) return NULL;

    struct keyboard_profile *profile = calloc(1, sizeof(*profile));
    if (!profile) return NULL;
    profile->repeat_rate = repeat_rate;
    profile->repeat_delay = repeat_delay;
    profile->logical.keymap_fd = -1;
    profile->logical.old_keymap_fd = -1;

    struct txkb_context *context = txkb_context_new(TXKB_CONTEXT_NO_FLAGS);
    if (!context) goto error;
    struct txkb_rule_names names = {
        .rules = rules,
        .model = model,
        .layout = layout,
        .variant = variant,
        .options = options,
    };
    const struct txkb_rule_names *rmlvo =
        (!rules && !model && !layout && !variant && !options) ? NULL : &names;
    profile->keymap = txkb_keymap_new_from_names(context, rmlvo,
        TXKB_KEYMAP_COMPILE_NO_FLAGS);
    txkb_context_unref(context);
    if (!profile->keymap) goto error;

    size_t keyboard_count = (size_t)wl_list_length(&s->keyboards);
    if (keyboard_count) {
        profile->stages = calloc(keyboard_count, sizeof(*profile->stages));
        if (!profile->stages) goto error;
        profile->stage_count = keyboard_count;
        for (size_t i = 0; i < profile->stage_count; i++) {
            profile->stages[i].keymap_fd = -1;
            profile->stages[i].old_keymap_fd = -1;
        }
    }

    size_t index = 0;
    struct keyboard *keyboard;
    wl_list_for_each(keyboard, &s->keyboards, link) {
        struct keyboard_stage *stage = &profile->stages[index++];
        stage->keyboard = keyboard;
        if (!keyboard_stage_prepare_physical(profile, stage, keyboard)) goto error;
        if (keyboard->xkb.keymap_size && keyboard->xkb.keymap_size == stage->keymap_size &&
                keyboard->xkb.keymap_hash[0] == stage->keymap_hash[0] &&
                keyboard->xkb.keymap_hash[1] == stage->keymap_hash[1]) {
            keyboard_stage_release(stage);
            stage->reuse_keymap = true;
            stage->modifiers = keyboard->xkb.modifiers;
            stage->shadow_modifiers = keyboard->shadow_modifiers;
            stage->leds = keyboard->xkb.leds;
        }
        stage->keymap_changed = !stage->reuse_keymap;
        stage->modifiers_changed = !stage->reuse_keymap &&
            !keyboard_modifiers_equal(&stage->modifiers,
                &keyboard->xkb.modifiers);
        stage->repeat_changed =
            keyboard->xkb.repeat_info.rate != profile->repeat_rate ||
            keyboard->xkb.repeat_info.delay != profile->repeat_delay;
    }

    if (s->logical_keyboard) {
        profile->has_logical = true;
        profile->logical.logical = true;
        if (!keyboard_stage_prepare_logical(s, profile, &profile->logical))
            goto error;
        struct keymap_slot *logical = &s->logical_keyboard->xkb;
        if (logical->keymap_size && logical->keymap_size == profile->logical.keymap_size &&
                logical->keymap_hash[0] == profile->logical.keymap_hash[0] &&
                logical->keymap_hash[1] == profile->logical.keymap_hash[1]) {
            keyboard_stage_release(&profile->logical);
            profile->logical.reuse_keymap = true;
            profile->logical.modifiers = logical->modifiers;
            profile->logical.leds = logical->leds;
        }
        profile->logical.keymap_changed = !profile->logical.reuse_keymap;
        profile->logical.modifiers_changed = !profile->logical.reuse_keymap &&
            !keyboard_modifiers_equal(&profile->logical.modifiers,
                &logical->modifiers);
        profile->logical.repeat_changed =
            logical->repeat_info.rate != profile->repeat_rate ||
            logical->repeat_info.delay != profile->repeat_delay;
        if (profile->logical.reuse_keymap && logical->keymap) {
            bool all_reuse = true;
            for (size_t i = 0; i < profile->stage_count; i++) {
                if (!profile->stages[i].reuse_keymap) {
                    all_reuse = false;
                    break;
                }
            }
            if (all_reuse) {
                struct txkb_keymap *shared = txkb_keymap_ref(logical->keymap);
                if (shared) {
                    txkb_keymap_unref(profile->keymap);
                    profile->keymap = shared;
                }
            }
        }
    }
    return profile;

error:
    keyboard_profile_finish(profile);
    return NULL;
}

static bool keyboard_stage_is_live(struct tomoe *s,
        const struct keyboard_stage *stage) {
    struct keyboard *keyboard;
    wl_list_for_each(keyboard, &s->keyboards, link)
        if (keyboard == stage->keyboard) return true;
    return false;
}

bool keyboard_profile_publish(struct tomoe *s, struct presentation *plan) {
    struct keyboard_profile *profile = plan ? plan->keyboard : NULL;
    if (!profile) return true;
    if ((size_t)wl_list_length(&s->keyboards) != profile->stage_count)
        return false;
    for (size_t i = 0; i < profile->stage_count; i++)
        if (!keyboard_stage_is_live(s, &profile->stages[i])) return false;
    if (profile->has_logical != (s->logical_keyboard != NULL)) return false;

    struct keymap_slot *active = s->logical_keyboard ?
        &s->logical_keyboard->xkb : NULL;
    bool active_keymap_changed = profile->has_logical &&
        profile->logical.keymap_changed;
    bool active_modifiers_changed = profile->has_logical &&
        (profile->logical.modifiers_changed ||
         profile->logical.keymap_changed);
    bool active_repeat_changed = profile->has_logical &&
        profile->logical.repeat_changed;

    for (size_t i = 0; i < profile->stage_count; i++) {
        struct keyboard_stage *stage = &profile->stages[i];
        struct keyboard *keyboard_record = stage->keyboard;
        struct keymap_slot *keyboard = &keyboard_record->xkb;
        if (stage->reuse_keymap) {
            keyboard->repeat_info.rate = profile->repeat_rate;
            keyboard->repeat_info.delay = profile->repeat_delay;
            continue;
        }
        stage->old_keymap = keyboard->keymap;
        stage->old_xkb_state = keyboard->xkb_state;
        stage->old_shadow_state = keyboard_record->shadow_state;
        stage->old_keymap_fd = keyboard->keymap_fd;
        keyboard->keymap = stage->keymap;
        keyboard->xkb_state = stage->xkb_state;
        keyboard_record->shadow_state = stage->shadow_state;
        keyboard->keymap_hash[0] = stage->keymap_hash[0];
        keyboard->keymap_hash[1] = stage->keymap_hash[1];
        keyboard->keymap_size = stage->keymap_size;
        keyboard->keymap_fd = stage->keymap_fd;
        memcpy(keyboard->led_indexes, stage->led_indexes,
            sizeof(keyboard->led_indexes));
        memcpy(keyboard->mod_indexes, stage->mod_indexes,
            sizeof(keyboard->mod_indexes));
        keyboard->modifiers = stage->modifiers;
        keyboard_record->shadow_modifiers = stage->shadow_modifiers;
        keyboard_record->explicit_depressed = 0;
        keyboard->repeat_info.rate = profile->repeat_rate;
        keyboard->repeat_info.delay = profile->repeat_delay;
        stage->keymap = NULL;
        stage->xkb_state = NULL;
        stage->shadow_state = NULL;
        stage->keymap_hash[0] = 0;
        stage->keymap_hash[1] = 0;
        stage->keymap_size = 0;
        stage->keymap_fd = -1;
    }

    if (profile->has_logical) {
        struct keyboard_stage *stage = &profile->logical;
        struct keymap_slot *logical = &s->logical_keyboard->xkb;
        if (stage->reuse_keymap) {
            logical->repeat_info.rate = profile->repeat_rate;
            logical->repeat_info.delay = profile->repeat_delay;
        } else {
            stage->old_keymap = logical->keymap;
            stage->old_xkb_state = logical->xkb_state;
            stage->old_projection_state =
                s->logical_keyboard->projection_state;
            stage->old_keymap_fd = logical->keymap_fd;
            logical->keymap = stage->keymap;
            logical->xkb_state = stage->xkb_state;
            s->logical_keyboard->projection_state = stage->projection_state;
            logical->keymap_hash[0] = stage->keymap_hash[0];
            logical->keymap_hash[1] = stage->keymap_hash[1];
            logical->keymap_size = stage->keymap_size;
            logical->keymap_fd = stage->keymap_fd;
            memcpy(logical->led_indexes, stage->led_indexes,
                sizeof(logical->led_indexes));
            memcpy(logical->mod_indexes, stage->mod_indexes,
                sizeof(logical->mod_indexes));
            logical->modifiers = stage->modifiers;
            logical->repeat_info.rate = profile->repeat_rate;
            logical->repeat_info.delay = profile->repeat_delay;
            stage->keymap = NULL;
            stage->xkb_state = NULL;
            stage->projection_state = NULL;
            stage->keymap_hash[0] = 0;
            stage->keymap_hash[1] = 0;
            stage->keymap_size = 0;
            stage->keymap_fd = -1;
            logical_refresh(s, false);
        }
    }

    for (size_t i = 0; i < profile->stage_count; i++)
        keyboard_stage_release_old(&profile->stages[i]);
    keyboard_stage_release_old(&profile->logical);

    struct keyboard_profile *old_profile = s->keyboard_profile;
    s->keyboard_profile = profile;
    plan->keyboard = NULL;
    free(profile->stages);
    profile->stages = NULL;
    profile->stage_count = 0;
    keyboard_profile_finish(old_profile);

    if (active && seat_get_keyboard(s->seat) == active) {
        if (active_keymap_changed || active_repeat_changed)
            seat_keyboard_keymap_changed(s->seat);
        if (active_modifiers_changed) seat_keyboard_notify_modifiers(s->seat, &active->modifiers);
    }

    return true;
}

int tomoe_present_keyboard(struct tomoe *s, const char *rules, const char *model,
        const char *layout, const char *variant, const char *options,
        int repeat_rate, int repeat_delay) {
    if (!s || !s->presentation) return 0;
    struct keyboard_profile *profile = keyboard_profile_prepare(s, rules, model,
        layout, variant, options, repeat_rate, repeat_delay);
    if (!profile) return 0;
    keyboard_profile_finish(s->presentation->keyboard);
    s->presentation->keyboard = profile;
    return 1;
}

bool keyboard_logical_init(struct tomoe *s, struct txkb_keymap *keymap,
        int repeat_rate, int repeat_delay) {
    if (!s || !keymap || s->logical_keyboard) return false;
    struct logical_keyboard *logical = calloc(1, sizeof(*logical));
    if (!logical) return false;
    logical->xkb.keymap_fd = -1;
    if (!keymap_slot_set(&logical->xkb, keymap)) {
        free(logical);
        return false;
    }
    logical->projection_state = txkb_state_new(keymap);
    if (!logical->projection_state) {
        keymap_slot_finish(&logical->xkb);
        free(logical);
        return false;
    }
    logical->xkb.repeat_info.rate = repeat_rate;
    logical->xkb.repeat_info.delay = repeat_delay;
    logical->xkb.modifiers = keyboard_modifiers_from_state(
        logical->projection_state);
    logical->xkb.leds = keyboard_leds_from_state(logical->projection_state,
        logical->xkb.led_indexes);
    s->logical_keyboard = logical;
    return true;
}

void keyboard_logical_finish(struct tomoe *s) {
    if (!s || !s->logical_keyboard) return;
    struct logical_keyboard *logical = s->logical_keyboard;
    if (s->seat && seat_get_keyboard(s->seat) == &logical->xkb)
        seat_set_keyboard(s->seat, NULL);

    txkb_state_unref(logical->projection_state);
    logical->projection_state = NULL;
    keymap_slot_finish(&logical->xkb);
    free(logical);
    s->logical_keyboard = NULL;
}

static void cursor_surface_destroy(struct wl_listener *listener, void *data) {
    struct tomoe *s = wl_container_of(listener, s, cursor_surface_destroy);
    detach(&s->cursor_surface_destroy);
    wl_list_init(&s->cursor_surface_destroy.link);
    s->cursor_surface = NULL;
}
static const char *const cursor_shape_names[] = { NULL, "default", "context-menu", "help", "pointer",
    "progress", "wait", "cell", "crosshair", "text", "vertical-text", "alias", "copy",
    "move", "no-drop", "not-allowed", "grab", "grabbing", "e-resize", "n-resize",
    "ne-resize", "nw-resize", "s-resize", "se-resize", "sw-resize", "w-resize",
    "ew-resize", "ns-resize", "nesw-resize", "nwse-resize", "col-resize", "row-resize",
    "all-scroll", "zoom-in", "zoom-out", "dnd-ask", "all-resize" };
const char *cursor_shape_name(uint32_t shape) {
    size_t count = sizeof(cursor_shape_names) / sizeof(cursor_shape_names[0]);
    return shape < count && cursor_shape_names[shape] ? cursor_shape_names[shape] : "default";
}
uint32_t cursor_shape_from_name(const char *name) {
    if (!name || !*name) return 1;
    size_t count = sizeof(cursor_shape_names) / sizeof(cursor_shape_names[0]);
    for (size_t i = 1; i < count; i++)
        if (cursor_shape_names[i] && strcmp(cursor_shape_names[i], name) == 0)
            return (uint32_t)i;
    return 1;
}
static void cursor_shape_release(struct tomoe *s, struct cursor_shape_entry *entry) {
    if (entry->texture) {
        if (s->cursor_image.texture == entry->texture && s->cursor_image.texture_borrowed)
            s->cursor_image.texture_borrowed = false;
        else
            texture_destroy(entry->texture);
    }
    buffer_drop(entry->buffer);
    *entry = (struct cursor_shape_entry){0};
}

void cursor_shapes_clear(struct tomoe *s) {
    for (size_t i = 0; i < CURSOR_SHAPE_CACHE; i++)
        if (s->cursor_shapes[i].buffer) cursor_shape_release(s, &s->cursor_shapes[i]);
    s->default_cursor = NULL;
}

static void cursor_theme_reload(struct tomoe *s) {
    if (!s->default_cursor) return;
    bool shown = s->cursor_image.buffer == s->default_cursor && !s->cursor_surface &&
        !s->cursor_hidden;
    cursor_shapes_clear(s);
    if (shown) cursor_shape_set(s, s->default_cursor_shape);
}

static void cursor_theme_watch(struct tomoe *s) {
    if (!s->cursor_theme_source) return;
    int old[CURSOR_THEME_WATCHES];
    for (size_t i = 0; i < CURSOR_THEME_WATCHES; i++) {
        old[i] = s->cursor_theme_watches[i].name ? s->cursor_theme_watches[i].wd : -1;
        free(s->cursor_theme_watches[i].name);
        s->cursor_theme_watches[i] = (struct cursor_theme_watch){ .wd = -1 };
    }
    const char *theme = getenv("XCURSOR_THEME");
    if (!theme || !*theme) theme = "default";
    char *path = xcursor_path(), *save = NULL;
    size_t count = 0;
    for (char *dir = path ? strtok_r(path, ":", &save) : NULL; dir && count < CURSOR_THEME_WATCHES;
            dir = strtok_r(NULL, ":", &save)) {
        if (dir[0] != '/') continue;
        char *at = strdup(dir), *name = strdup(theme);
        while (at && name) {
            int wd = inotify_add_watch(s->cursor_theme_fd, at, IN_ONLYDIR | IN_CREATE |
                IN_MOVED_TO | IN_DELETE | IN_MOVED_FROM | IN_DELETE_SELF | IN_MOVE_SELF);
            if (wd >= 0) {
                s->cursor_theme_watches[count++] = (struct cursor_theme_watch){ wd, name };
                name = NULL;
                break;
            }
            char *slash = strrchr(at, '/');
            if ((errno != ENOENT && errno != ENOTDIR) || !slash || slash == at) break;
            free(name);
            name = strdup(slash + 1);
            *slash = '\0';
        }
        free(at);
        free(name);
    }
    free(path);
    for (size_t i = 0; i < CURSOR_THEME_WATCHES; i++) {
        bool kept = old[i] < 0;
        for (size_t j = 0; j < count && !kept; j++) kept = s->cursor_theme_watches[j].wd == old[i];
        if (!kept) inotify_rm_watch(s->cursor_theme_fd, old[i]);
    }
}

static int cursor_theme_changed(int fd, uint32_t mask, void *data) {
    struct tomoe *s = data;
    _Alignas(struct inotify_event) char buffer[4096];
    bool changed = false;
    ssize_t length;
    while ((length = read(fd, buffer, sizeof(buffer))) > 0)
        for (char *at = buffer; at < buffer + length;) {
            const struct inotify_event *event = (const struct inotify_event *)at;
            if (event->mask & IN_Q_OVERFLOW) changed = true;
            for (size_t i = 0; i < CURSOR_THEME_WATCHES; i++) {
                const struct cursor_theme_watch *slot = &s->cursor_theme_watches[i];
                if (slot->name && slot->wd == event->wd &&
                        ((event->mask & (IN_DELETE_SELF | IN_MOVE_SELF | IN_IGNORED)) ||
                         (event->len && !strcmp(event->name, slot->name))))
                    changed = true;
            }
            at += sizeof(*event) + event->len;
        }
    if (!changed) return 0;
    cursor_theme_watch(s);
    cursor_theme_reload(s);
    return 0;
}

static void cursor_theme_arm(struct tomoe *s) {
    if (s->cursor_theme_source) return;
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0) return;
    s->cursor_theme_source = wl_event_loop_add_fd(wl_display_get_event_loop(s->display), fd,
        WL_EVENT_READABLE, cursor_theme_changed, s);
    if (!s->cursor_theme_source) {
        close(fd);
        return;
    }
    s->cursor_theme_fd = fd;
    cursor_theme_watch(s);
}

void cursor_theme_unwatch(struct tomoe *s) {
    if (!s->cursor_theme_source) return;
    wl_event_source_remove(s->cursor_theme_source);
    s->cursor_theme_source = NULL;
    close(s->cursor_theme_fd);
    for (size_t i = 0; i < CURSOR_THEME_WATCHES; i++) {
        free(s->cursor_theme_watches[i].name);
        s->cursor_theme_watches[i].name = NULL;
    }
}

void cursor_shape_set(struct tomoe *s, uint32_t shape) {
    static const char *const *names = cursor_shape_names;
    static const char *const fallback[] = { NULL, "left_ptr", "context-menu", "question_arrow",
        "hand2", "left_ptr_watch", "watch", "plus", "crosshair", "xterm", "vertical-text",
        "dnd-link", "dnd-copy", "dnd-move", "dnd-none", "crossed_circle", "openhand",
        "closedhand", "right_side", "top_side", "top_right_corner", "top_left_corner",
        "bottom_side", "bottom_right_corner", "bottom_left_corner", "left_side",
        "sb_h_double_arrow", "sb_v_double_arrow", "fd_double_arrow", "bd_double_arrow",
        "sb_h_double_arrow", "sb_v_double_arrow", "fleur", "zoom-in", "zoom-out",
        "dnd-ask", "fleur" };
    if (!shape || shape >= sizeof(cursor_shape_names) / sizeof(cursor_shape_names[0])) return;
    bool was_hidden = s->cursor_hidden;
    s->cursor_hidden = false;
    if (s->cursor_surface) cursor_surface_destroy(&s->cursor_surface_destroy, NULL);
    float scale = 1;
    struct output *o;
    wl_list_for_each(o, &s->outputs, link)
        if (o->screen->enabled && o->screen->scale > scale) scale = o->screen->scale;
    if (!s->default_cursor || s->default_cursor_scale != scale ||
            s->default_cursor_shape != shape) {
        struct cursor_shape_entry *entry = NULL, *oldest = NULL;
        for (size_t i = 0; i < CURSOR_SHAPE_CACHE; i++) {
            struct cursor_shape_entry *e = &s->cursor_shapes[i];
            if (e->buffer && e->shape == shape && e->scale == scale) {
                entry = e;
                break;
            }
            if (!oldest || (oldest->buffer && (!e->buffer || e->used < oldest->used))) oldest = e;
        }
        if (entry) {
            entry->used = ++s->cursor_shape_clock;
            s->default_cursor = entry->buffer;
            s->default_cursor_scale = scale;
            s->default_cursor_shape = shape;
            s->default_hotspot_x = entry->hotspot_x;
            s->default_hotspot_y = entry->hotspot_y;
            cursor_show(s, s->default_cursor, s->default_hotspot_x, s->default_hotspot_y, scale);
            if (was_hidden) cursor_trail_wake(s);
            return;
        }
        int x, y;
        cursor_theme_arm(s);
        struct buffer *image = xcursor_load(names[shape], scale, &x, &y);
        if (!image) image = xcursor_load(fallback[shape], scale, &x, &y);
        if (!image && shape != 1) image = xcursor_load("left_ptr", scale, &x, &y);
        if (!image) {
            static const char *const arrow[] = {
                "B...........", "BB..........", "BWB.........", "BWWB........",
                "BWWWB.......", "BWWWWB......", "BWWWWWB.....", "BWWWWWWB....",
                "BWWWWWWWB...", "BWWWWWWWWB..", "BWWWWWWWWWB.", "BWWWWWWBBBBB",
                "BWWWBWWB....", "BWWBBWWB....", "BWB..BWWB...", "BB...BWWB...",
                "B.....BWWB..", "......BWWB..", ".......BB..." };
            tomoe_log(LOG_ERROR, "tomoe: no cursor theme loaded, drawing the built-in arrow");
            int w = (int)ceil(12 * scale), h = (int)ceil(19 * scale);
            uint32_t *pixels = malloc((size_t)w * h * 4);
            if (pixels)
                for (int py = 0; py < h; py++)
                    for (int px = 0; px < w; px++) {
                        char c = arrow[(int)(py / scale) < 19 ? (int)(py / scale) : 18]
                                      [(int)(px / scale) < 12 ? (int)(px / scale) : 11];
                        pixels[py * w + px] = c == 'B' ? 0xff000000 : c == 'W' ? 0xffffffff : 0;
                    }
            image = pixels ? pixel_buffer_create(w, h, (size_t)w * 4, DRM_FORMAT_ARGB8888, pixels) : NULL;
            free(pixels);
            x = y = 0;
        }
        if (!image) return;
        struct cursor_shape_entry evicted = *oldest;
        *oldest = (struct cursor_shape_entry){ image, NULL, scale, shape, x, y,
            ++s->cursor_shape_clock };
        s->default_cursor = image;
        s->default_cursor_scale = scale;
        s->default_cursor_shape = shape;
        s->default_hotspot_x = x;
        s->default_hotspot_y = y;
        cursor_show(s, s->default_cursor, s->default_hotspot_x, s->default_hotspot_y, scale);
        if (evicted.buffer) cursor_shape_release(s, &evicted);
        if (was_hidden) cursor_trail_wake(s);
        return;
    }
    cursor_show(s, s->default_cursor, s->default_hotspot_x, s->default_hotspot_y, scale);
    if (was_hidden) cursor_trail_wake(s);
}

void cursor_default(struct tomoe *s) {
    cursor_shape_set(s, 1);
}

void pointer_sync_cursors(struct tomoe *s) {
    if (s->stopping) return;
    cursor_glass_track(s);
    double scale = 1.0;
    struct output *o;
    wl_list_for_each(o, &s->outputs, link) {
        struct box box;
        physical_output_box(o, &box);
        screen_cursor_move(o->screen, s->pointer_x - o->x, s->pointer_y - o->y);
        bool visible = output_is_active(o) && s->pointer_x >= box.x && s->pointer_y >= box.y &&
            s->pointer_x < (double)box.x + box.width && s->pointer_y < (double)box.y + box.height;
        if (!s->cursor_surface) continue;
        if (visible) {
            surface_send_enter(s->cursor_surface, o->screen);
            scale = fmax(scale, snapped_scale(o->screen->scale));
        } else {
            surface_send_leave(s->cursor_surface, o->screen);
        }
    }
    if (s->cursor_surface) surface_set_scale(s->cursor_surface, scale);
    capture_cursor_update(s);
}

static void clamp_pointer(struct tomoe *s, struct screen *mapped, double *x, double *y) {
    double nearest = HUGE_VAL, nearest_x = *x, nearest_y = *y;
    struct output *o;
    wl_list_for_each(o, &s->outputs, link) {
        if (!o->screen->enabled || (mapped && mapped != o->screen)) continue;
        struct box box;
        physical_output_box(o, &box);
        if (box.width <= 0 || box.height <= 0) continue;
        double cx = fmax(box.x, fmin(*x, (double)box.x + box.width - 1.0 / 256.0));
        double cy = fmax(box.y, fmin(*y, (double)box.y + box.height - 1.0 / 256.0));
        double distance = (cx-*x)*(cx-*x) + (cy-*y)*(cy-*y);
        if (distance < nearest) { nearest = distance; nearest_x = cx; nearest_y = cy; }
    }
    *x = nearest_x; *y = nearest_y;
}

static void keyboard_enter(struct tomoe *s, struct surface *surface) {
    if (!surface) {
        seat_keyboard_notify_clear_focus(s->seat);
        constraint_refresh(s);
        return;
    }
    struct keymap_slot *keyboard = s->logical_keyboard ?
        &s->logical_keyboard->xkb : seat_get_keyboard(s->seat);
    uint32_t keys[TOMOE_KEYCODE_COUNT];
    size_t count = keyboard_pressed(s, keys);
    struct keyboard_modifiers empty = {0};
    struct surface *old_surface = s->seat->keyboard_state.focused_surface;
    seat_keyboard_notify_enter(s->seat, surface, keys, count,
        keyboard ? &keyboard->modifiers : &empty);
    if (old_surface != s->seat->keyboard_state.focused_surface) {
        s->latest_keyboard_enter_serial = wl_display_get_serial(s->display);
        s->have_keyboard_enter_serial = true;
    }
    constraint_refresh(s);
}
void update_keyboard_focus(struct tomoe *s) {
    if (lock_active(s)) { keyboard_enter(s, lock_keyboard_surface(s)); return; }
    struct layer *l;
    for (int layer = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY; layer >= 0; layer--) {
        wl_list_for_each(l, &s->layers, link) {
            if (layer_of(l) != layer || !l->mapped || !visible_of(l) ||
                    !l->tree || !l->tree->enabled) continue;
            if (keyboard_of(l) != ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE) continue;
            keyboard_enter(s, l->wlr->surface);
            return;
        }
    }
    struct window *w = find_window(s, s->focused);
    keyboard_enter(s, w ? surface_of(w) : NULL);
}

uint32_t tomoe_keyboard_focus(struct tomoe *s) {
    if (!s || !s->seat) return 0;
    struct surface *surface = s->seat->keyboard_state.focused_surface;
    return window_surface_mapped(s, surface)
        ? find_window_id_for_surface(s, surface) : 0;
}

void grab_clear(struct tomoe *s) {
    if (s->grab_mode == 0) return;
    motion_drag_end(s);
    s->grab_mode = 0;
    s->grab_id = 0;
    cursor_default(s);
    schedule_scene(s);
}
static bool mapped_grab_target(struct tomoe *s, uint32_t id) {
    struct layer *l = find_layer(s, id);
    return find_window(s, id) || (l && l->mapped);
}
int tomoe_grab(struct tomoe *s, uint32_t id, int mode) {
    if (mode == 0) { grab_clear(s); return 1; }
    if (mode < 1 || mode > 3 || (mode != 3 && !mapped_grab_target(s, id))) {
        grab_clear(s);
        return 0;
    }
    s->grab_id = id;
    s->grab_mode = mode;
    s->grab_x = s->pointer_x;
    s->grab_y = s->pointer_y;
    if (s->seat->pointer_state.button_count) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        uint32_t msec = (uint32_t)(now.tv_sec * 1000 + now.tv_nsec / 1000000);
        while (s->seat->pointer_state.button_count) {
            seat_pointer_notify_button(s->seat, msec,
                s->seat->pointer_state.buttons[0].button,
                WL_POINTER_BUTTON_STATE_RELEASED);
        }
        seat_pointer_notify_frame(s->seat);
    }
    seat_pointer_notify_clear_focus(s->seat);
    motion_drag_begin(s);
    return 1;
}
uint32_t tomoe_grab_id(struct tomoe *s) {
    return s->grab_mode == 0 ? 0 : s->grab_id;
}
int tomoe_grab_mode(struct tomoe *s) {
    return s->grab_mode;
}
#define POINTER_BINDING 0x40000000u
#define SCROLL_BINDING (POINTER_BINDING + 0x10000u)
#define DOUBLE_TAP_BINDING (SCROLL_BINDING + 0x10000u)
static int solo_mod_for_sym(txkb_keysym_t sym) {
    if (sym == 0xffebU || sym == 0xffecU) return 1;
    if (sym == 0xffe9U || sym == 0xffeaU) return 2;
    if (sym == 0xffe3U || sym == 0xffe4U) return 3;
    if (sym == 0xffe1U || sym == 0xffe2U) return 4;
    return 0;
}
uint32_t tomoe_keysym(const char *name) {
    static const char *const buttons[] = { "left", "right", "middle", "side", "extra",
        "forward", "back" };
    static const char *const scrolls[] = { "up", "down", "left", "right" };
    static const char *const double_taps[] = { "super", "alt", "control", "shift" };
    if (strncmp(name, "button-", 7) == 0) {
        for (uint32_t i = 0; i < 7; i++)
            if (strcmp(name + 7, buttons[i]) == 0) return POINTER_BINDING + 272 + i;
        char *end;
        unsigned long code = strtoul(name + 7, &end, 10);
        return *end || end == name + 7 || code == 0 || code > 0xffff ? 0 : POINTER_BINDING + code;
    }
    if (strncmp(name, "scroll-", 7) == 0) {
        for (uint32_t i = 0; i < 4; i++)
            if (strcmp(name + 7, scrolls[i]) == 0) return SCROLL_BINDING + i;
        return 0;
    }
    if (strncmp(name, "double-tap-", 11) == 0) {
        for (uint32_t i = 0; i < 4; i++)
            if (strcmp(name + 11, double_taps[i]) == 0) return DOUBLE_TAP_BINDING + i;
        return 0;
    }
    return txkb_keysym_from_name(name, TXKB_KEYSYM_CASE_INSENSITIVE);
}
static void binding_free(struct binding *binding) {
    if (!binding) return;
    free(binding->owner);
    free(binding->press);
    free(binding->release);
    free(binding);
}

static void binding_ref(struct binding *binding) {
    if (binding) {
        if (binding->references == UINT32_MAX) abort();
        binding->references++;
    }
}

static void binding_unref(struct binding *binding) {
    if (!binding) return;
    if (--binding->references == 0) binding_free(binding);
}

static void release_binding_list(struct wl_list *bindings, bool deactivate) {
    struct binding *binding, *next;
    wl_list_for_each_safe(binding, next, bindings, link) {
        wl_list_remove(&binding->link);
        if (deactivate) binding->active = false;
        binding_unref(binding);
    }
}

struct binding_entry {
    struct binding *binding;
    struct binding_entry *next;
};

struct binding_index {
    struct binding_entry **slots;
    struct binding_entry *entries;
    size_t capacity, count;
};

static uint32_t binding_hash(uint32_t modifiers, uint32_t keysym) {
    uint32_t hash = keysym * 2654435761u;
    hash ^= modifiers * 40503u;
    return hash ^ hash >> 16;
}

static uint32_t binding_sym(uint32_t keysym) {
    return keysym >= POINTER_BINDING ? keysym : txkb_keysym_to_lower(keysym);
}

static void binding_index_free(struct tomoe *s) {
    struct binding_index *index = s->binding_index;
    if (!index) return;
    free(index->slots);
    free(index->entries);
    free(index);
    s->binding_index = NULL;
}

static void binding_index_build(struct tomoe *s) {
    binding_index_free(s);
    size_t count = 0;
    struct binding *binding;
    wl_list_for_each(binding, &s->bindings, link) count++;
    if (!count) return;
    struct binding_index *index = calloc(1, sizeof(*index));
    if (!index) return;
    size_t capacity = 16;
    while (capacity < count * 2) capacity *= 2;
    index->slots = calloc(capacity, sizeof(*index->slots));
    index->entries = calloc(count, sizeof(*index->entries));
    if (!index->slots || !index->entries) {
        free(index->slots);
        free(index->entries);
        free(index);
        return;
    }
    index->capacity = capacity;
    wl_list_for_each_reverse(binding, &s->bindings, link) {
        uint32_t slot = binding_hash(binding->modifiers, binding->keysym) &
            (uint32_t)(capacity - 1);
        index->entries[index->count] = (struct binding_entry){
            .binding = binding, .next = index->slots[slot] };
        index->slots[slot] = &index->entries[index->count];
        index->count++;
    }
    s->binding_index = index;
}

static struct binding *binding_find(struct tomoe *s, uint32_t modifiers,
        uint32_t keysym, const char *owner) {
    struct binding_index *index = s->binding_index;
    if (!index) return NULL;
    keysym = binding_sym(keysym);
    uint32_t slot = binding_hash(modifiers, keysym) & (uint32_t)(index->capacity - 1);
    for (struct binding_entry *entry = index->slots[slot]; entry; entry = entry->next) {
        struct binding *binding = entry->binding;
        if (!binding->active || binding->modifiers != modifiers ||
                binding->keysym != keysym) continue;
        if (owner && strcmp(binding->owner, owner) != 0) continue;
        return binding;
    }
    return NULL;
}

static void keyboard_latches_cancel(struct tomoe *s);
void input_lock_begin(struct tomoe *s) {
    grab_clear(s);
    keyboard_latches_cancel(s);
    pointer_refresh(s);
}
static void keyboard_latches_cancel(struct tomoe *s) {
    struct keyboard *keyboard;
    wl_list_for_each(keyboard, &s->keyboards, link) {
        for (size_t code = 0; code < sizeof(keyboard->latches) /
                sizeof(keyboard->latches[0]); code++) {
            struct binding_latch *latch = &keyboard->latches[code];
            if (!latch->binding) continue;
            binding_unref(latch->binding);
            latch->binding = NULL;
        }
    }
}

static bool next_binding_id(struct tomoe *s, uint64_t *id) {
    if (!s || !id || s->next_binding_id == 0) return false;
    *id = s->next_binding_id;
    if (s->next_binding_id == UINT64_MAX) s->next_binding_id = 0;
    else s->next_binding_id++;
    return true;
}

static bool next_device_id(struct tomoe *s, uint64_t *id) {
    if (!s || !id || s->next_device_id == 0) return false;
    *id = s->next_device_id;
    if (s->next_device_id == UINT64_MAX) s->next_device_id = 0;
    else s->next_device_id++;
    return true;
}

static int add_binding(struct tomoe *s, struct wl_list *bindings,
        uint32_t modifiers, uint32_t keysym, const char *owner,
        const char *press, const char *release, uint64_t source_id,
        bool active) {
    static uint64_t order;
    if (!s || !bindings || !owner || !press) return 0;
    uint64_t id;
    if (!next_binding_id(s, &id)) return 0;
    struct binding *binding = calloc(1, sizeof(*binding));
    if (!binding) return 0;
    binding->owner = strdup(owner);
    binding->press = strdup(press);
    binding->release = release ? strdup(release) : NULL;
    if (!binding->owner || !binding->press || (release && !binding->release)) {
        binding_free(binding);
        return 0;
    }
    binding->modifiers = modifiers;
    binding->keysym = binding_sym(keysym);
    binding->order = ++order;
    binding->source_id = source_id;
    binding->id = id;
    binding->references = 1;
    binding->active = active;
    wl_list_insert(bindings, &binding->link);
    return 1;
}

void tomoe_clear_bindings(struct tomoe *s) {
    if (s) {
        keyboard_latches_cancel(s);
        binding_index_free(s);
        release_binding_list(&s->bindings, true);
    }
}


int tomoe_present_bind(struct tomoe *s, uint32_t modifiers, uint32_t keysym,
        const char *owner, const char *press, const char *release,
        uint64_t source_id) {
    if (!s || !s->presentation || !s->presentation->replace_bindings) return 0;
    return add_binding(s, &s->presentation->bindings, modifiers, keysym,
        owner, press, release, source_id, false);
}

static bool binding_equivalent(const struct binding *left,
        const struct binding *right) {
    if (!left || !right || left->source_id == 0 || right->source_id == 0)
        return false;
    if (left->modifiers != right->modifiers || left->keysym != right->keysym ||
            left->source_id != right->source_id ||
            strcmp(left->owner, right->owner) != 0 ||
            strcmp(left->press, right->press) != 0) return false;
    if (!left->release || !right->release) return left->release == right->release;
    return strcmp(left->release, right->release) == 0;
}

static struct binding *find_equivalent_binding(struct wl_list *bindings,
        const struct binding *old) {
    struct binding *binding;
    wl_list_for_each(binding, bindings, link) {
        if (!binding->matched && binding_equivalent(old, binding)) return binding;
    }
    return NULL;
}

void presentation_bindings_finish(struct presentation *plan) {
    if (plan) release_binding_list(&plan->bindings, false);
}

static void keyboard_latches_adopt(struct tomoe *s) {
    struct keyboard *keyboard;
    wl_list_for_each(keyboard, &s->keyboards, link) {
        for (size_t code = 0; code < sizeof(keyboard->latches) /
                sizeof(keyboard->latches[0]); code++) {
            struct binding_latch *latch = &keyboard->latches[code];
            struct binding *old = latch->binding;
            if (!latch->consumed || !old) continue;
            if (!old->active || !old->replacement) {
                binding_unref(old);
                latch->binding = NULL;
                continue;
            }
            binding_ref(old->replacement);
            latch->binding = old->replacement;
            binding_unref(old);
        }
    }
}

void presentation_input_publish(struct tomoe *s, struct presentation *plan) {
    if (plan->replace_bindings) {
        struct binding *old, *candidate;
        wl_list_for_each(old, &s->bindings, link) {
            old->replacement = NULL;
            candidate = find_equivalent_binding(&plan->bindings, old);
            if (candidate) {
                candidate->matched = true;
                candidate->id = old->id;
                old->replacement = candidate;
            }
        }
        keyboard_latches_adopt(s);

        wl_list_for_each(old, &s->bindings, link) {
            old->active = false;
            old->replacement = NULL;
        }
        release_binding_list(&s->bindings, false);
        struct binding *binding;
        wl_list_for_each(binding, &plan->bindings, link) {
            binding->active = true;
            binding->matched = false;
        }
        if (!wl_list_empty(&plan->bindings))
            wl_list_insert_list(&s->bindings, &plan->bindings);
        wl_list_init(&plan->bindings);
        binding_index_build(s);
    }
    if (s->grab_id != plan->grab_id || s->grab_mode != plan->grab_mode)
        tomoe_grab(s, plan->grab_id, plan->grab_mode);
    if (plan->grab_staged) {
        bool owner_changed = (!s->grab_owner != !plan->grab_owner) ||
            (s->grab_owner && plan->grab_owner &&
             strcmp(s->grab_owner, plan->grab_owner) != 0);
        if (owner_changed) grab_repeat_cancel(s);
        free(s->grab_owner);
        free(s->grab_otherwise);
        s->grab_owner = plan->grab_owner;
        s->grab_otherwise = plan->grab_otherwise;
        s->grab_source = plan->grab_source;
        plan->grab_owner = plan->grab_otherwise = NULL;
    }
}

static uint32_t pointer_target(struct tomoe *s, struct surface **surface,
        double *sx, double *sy) {
    return physical_hit_test(s, s->pointer_x, s->pointer_y, surface, sx, sy);
}
static void ui_cancel_client_edges(struct tomoe *s);
static void pointer_release_client_buttons(struct tomoe *s, uint32_t time) {
    ui_cancel_client_edges(s);
    if (!s->seat->pointer_state.button_count) return;
    while (s->seat->pointer_state.button_count)
        seat_pointer_notify_button(s->seat, time,
            s->seat->pointer_state.buttons[0].button, WL_POINTER_BUTTON_STATE_RELEASED);
    seat_pointer_notify_frame(s->seat);
}
static void ui_hover(struct tomoe *s, const struct ui_hit *hit) {
    uint64_t id = hit && hit->hover && hit->key ? hit->callback_id : 0;
    if (id == s->ui_hovered) return;
    s->ui_hovered = id;
    if (!id || !hit || !hit->hover || !hit->key || s->stopping) return;
    struct tomoe_event *event = policy_event_push(s, EV_UI);
    if (!event) return;
    event->source_id = hit->source_id;
    event->binding_or_callback_id = hit->callback_id;
    event->fx = hit->x;
    event->fy = hit->y;
    event->str[0] = policy_event_cstring(s, hit->owner);
    event->str[1] = policy_event_cstring(s, hit->name);
    event->str[2] = policy_event_cstring(s, hit->output);
    event->str[3] = policy_event_cstring(s, hit->key);
    event->time_us = policy_event_cstring(s, hit->hover);
}

static void hover_event(struct tomoe *s, uint32_t state, uint32_t id, bool moved) {
    struct tomoe_event *event = policy_event_push(s, EV_POINTER);
    if (!event) return;
    event->id = id;
    event->state = state;
    event->button = moved ? 1 : 0;
}
static void pointer_motion(struct tomoe *s, uint32_t time, bool moved) {
    struct surface *surface = NULL; double sx = 0, sy = 0;
    uint32_t id = pointer_target(s, &surface, &sx, &sy);
    uint32_t hovered = find_window(s, id) ? id : 0;
    if (hovered != s->hovered && !lock_active(s)) {
        if (!s->motion.plan.fast || s->motion.plan.hover) {
            if (s->hovered) hover_event(s, POLICY_POINTER_LEAVE, s->hovered, moved);
            if (hovered) hover_event(s, POLICY_POINTER_ENTER, hovered, moved);
        }
        s->hovered = hovered;
    }
    if (surface) {
        ui_hover(s, NULL);
        if (surface == s->seat->pointer_state.focused_surface &&
                sx == s->seat->pointer_state.sx && sy == s->seat->pointer_state.sy) return;
        struct surface *old_surface = s->seat->pointer_state.focused_surface;
        if (old_surface != surface && !s->seat->drag) pointer_release_client_buttons(s, time);
        seat_pointer_notify_enter(s->seat, surface, sx, sy);
        if (old_surface != s->seat->pointer_state.focused_surface) {
            s->latest_pointer_enter_serial = wl_display_get_serial(s->display);
            s->have_pointer_enter_serial = true;
        }
        seat_pointer_notify_motion(s->seat, time, sx, sy);
        constraint_focus(s, surface, sx, sy);
    } else {
        constraint_focus(s, NULL, 0, 0);
        struct ui_hit hit;
        bool over_ui = ui_hit_at(s, s->pointer_x, s->pointer_y, &hit);
        ui_hover(s, over_ui ? &hit : NULL);
        if (!s->seat->drag && (s->seat->pointer_state.focused_surface || over_ui))
            pointer_release_client_buttons(s, time);
        seat_pointer_notify_clear_focus(s->seat);
        cursor_shape_set(s, s->ui_cursor_shape ? s->ui_cursor_shape : 1);
    }
}
void pointer_refresh(struct tomoe *s) {
    if (s->stopping || !s->seat) return;
    double x = s->pointer_x, y = s->pointer_y;
    clamp_pointer(s, NULL, &s->pointer_x, &s->pointer_y);
    if (x != s->pointer_x || y != s->pointer_y) {
        s->grab_x = s->pointer_x; s->grab_y = s->pointer_y;
    }
    bool moved = x != s->pointer_x || y != s->pointer_y;
    pointer_sync_cursors(s);
    moved = pointer_trail_record(s, 0) || moved;
    cursor_motion_advance(s, animation_now());
    if (moved) ui_pointer_moved(s);
    if (s->grab_mode != 0) return;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    pointer_motion(s, (uint32_t)(now.tv_sec * 1000 + now.tv_nsec / 1000000), false);
    seat_pointer_notify_frame(s->seat);
}
static void grab_motion(struct tomoe *s) {
    double x = s->pointer_x, y = s->pointer_y;
    double old_x = s->grab_x, old_y = s->grab_y;
    s->grab_x = x; s->grab_y = y;
    if (s->grab_mode == 3 || find_window(s, s->grab_id)) {
        screen_to_world(s, &x, &y);
        screen_to_world(s, &old_x, &old_y);
    }
    queue_grab_motion(s, s->grab_id, s->grab_mode, pixel_round(x), pixel_round(y),
        pixel_round(x) - pixel_round(old_x), pixel_round(y) - pixel_round(old_y));
}
static void pointer_update(struct tomoe *s, uint32_t time) {
    capture_cursor_update(s);
    pointer_sync_cursors(s);
    input_stream_pointer(s, time);
    pointer_trail_record(s, time);
    cursor_motion_advance(s, animation_now());
    ui_pointer_moved(s);
    drag_icons_refresh(s);
    if (s->screenshot && !lock_active(s)) { screenshot_motion(s); return; }
    if (s->grab_mode != 0) {
        if (motion_drag_motion(s)) return;
        grab_motion(s);
        return;
    }
    pointer_motion(s, time, true);
    motion_wake(s);
}
static void input_pointer_motion_body(struct pointer_motion *event) {
    struct tomoe *s = event->device->server;
    timing_input(s, s->grab_mode ? TIMING_DRAG : TIMING_POINTER);
    idle_notify_activity(s);
    relative_motion_forward(s, event->time_msec, event->delta_x, event->delta_y,
        event->unaccel_dx, event->unaccel_dy);
    struct screen *mapped = virtual_pointer_output(s, event->device);
    struct output *previous = output_at_physical(s, s->pointer_x, s->pointer_y);
    double scale = mapped ? snapped_scale(mapped->scale) :
        previous ? snapped_scale(previous->screen->scale) : reference_scale(s);
    double x = s->pointer_x, y = s->pointer_y;
    if (isfinite(event->delta_x)) x += event->delta_x * scale;
    if (isfinite(event->delta_y)) y += event->delta_y * scale;
    clamp_pointer(s, mapped, &x, &y);
    if (s->grab_mode == 0 && !constraint_allows(s, x, y)) return;
    s->pointer_x = x; s->pointer_y = y;
    pointer_update(s, event->time_msec);
}
static struct screen *named_pointer_output(struct tomoe *s, struct input_device *pointer) {
    if (!pointer->output_name) return NULL;
    struct output *o;
    wl_list_for_each(o, &s->outputs, link) {
        if (o->screen->enabled && strcmp(o->screen->name, pointer->output_name) == 0)
            return o->screen;
    }
    return NULL;
}
static void input_pointer_absolute_body(struct pointer_absolute *event) {
    struct tomoe *s = event->device->server;
    timing_input(s, s->grab_mode ? TIMING_DRAG : TIMING_POINTER);
    idle_notify_activity(s);
    struct screen *mapped = virtual_pointer_output(s, event->device);
    double x = event->x, y = event->y;
    if (!mapped) {
        mapped = named_pointer_output(s, event->device);
        if (event->device->output_name && !mapped) return;
        if (mapped) {
            struct fbox point = {.x = x, .y = y};
            fbox_transform(&point, &point, mapped->transform, 1, 1);
            x = point.x; y = point.y;
        }
    }
    struct box extent = {0};
    bool first = true;
    struct output *o;
    wl_list_for_each(o, &s->outputs, link) {
        if (!o->screen->enabled || (mapped && mapped != o->screen)) continue;
        struct box box;
        physical_output_box(o, &box);
        if (first) { extent = box; first = false; }
        else {
            int right = fmax(extent.x + extent.width, box.x + box.width);
            int bottom = fmax(extent.y + extent.height, box.y + box.height);
            extent.x = fmin(extent.x, box.x); extent.y = fmin(extent.y, box.y);
            extent.width = right - extent.x; extent.height = bottom - extent.y;
        }
    }
    if (first) return;
    if (isfinite(x)) s->pointer_x = extent.x + x * extent.width;
    if (isfinite(y)) s->pointer_y = extent.y + y * extent.height;
    clamp_pointer(s, mapped, &s->pointer_x, &s->pointer_y);
    pointer_update(s, event->time_msec);
}
struct ui_pointer {
    struct ui_pointer *next;
    struct tomoe *server;
    struct input_device *pointer;
    struct wl_listener destroy;
    struct { uint32_t button; bool consumed; } buttons[32];
    size_t count;
};
#define UI_POINTERS 64
static struct ui_pointer ui_pointer_pool[UI_POINTERS];
static void ui_cancel_client_edges(struct tomoe *s) {
    for (struct ui_pointer *pointer = s->ui_pointers; pointer; pointer = pointer->next)
        for (size_t i = 0; i < pointer->count; i++) pointer->buttons[i].consumed = true;
}
static void ui_pointer_destroy(struct wl_listener *listener, void *data) {
    struct ui_pointer *pointer = wl_container_of(listener, pointer, destroy);
    struct tomoe *s = pointer->server;
    struct ui_pointer **link = &s->ui_pointers;
    while (*link && *link != pointer) link = &(*link)->next;
    if (*link) *link = pointer->next;
    detach(&pointer->destroy);
    if (!s->stopping && s->seat) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        uint32_t time = (uint32_t)(now.tv_sec * 1000 + now.tv_nsec / 1000000);
        bool released = false;
        for (size_t i = 0; i < pointer->count; i++) {
            if (pointer->buttons[i].consumed) continue;
            seat_pointer_notify_button(s->seat, time,
                pointer->buttons[i].button, WL_POINTER_BUTTON_STATE_RELEASED);
            released = true;
        }
        if (released) seat_pointer_notify_frame(s->seat);
    }
    *pointer = (struct ui_pointer){0};
}
void ui_input_finish(struct tomoe *s) {
    while (s->ui_pointers) ui_pointer_destroy(&s->ui_pointers->destroy, NULL);
}
static bool ui_pointer_button(struct tomoe *s, struct pointer_button *input) {
    struct ui_pointer *pointer;
    for (pointer = s->ui_pointers; pointer; pointer = pointer->next)
        if (pointer->pointer == input->device) break;
    if (pointer) {
        for (size_t i = 0; i < pointer->count; i++) {
            if (pointer->buttons[i].button != input->button) continue;
            if (input->state == WL_POINTER_BUTTON_STATE_RELEASED) {
                bool consumed = pointer->buttons[i].consumed;
                pointer->buttons[i] = pointer->buttons[--pointer->count];
                if (!pointer->count) ui_pointer_destroy(&pointer->destroy, NULL);
                if (input->button == 272) ui_pointer_buttons(s, s->ui_buttons & ~1u);
                return consumed;
            }
            return true;
        }
    }
    if (input->state != WL_POINTER_BUTTON_STATE_PRESSED) return false;
    struct ui_hit hit;
    bool consumed = s->grab_mode == 0 && ui_hit_at(s, s->pointer_x, s->pointer_y, &hit);
    if (!pointer) {
        for (size_t i = 0; i < UI_POINTERS && !pointer; i++)
            if (!ui_pointer_pool[i].server) pointer = &ui_pointer_pool[i];
        if (!pointer) {
            tomoe_log(LOG_ERROR, "tomoe: %d pointer devices already hold buttons; dropping a press "
                "of button %u", UI_POINTERS, input->button);
            return true;
        }
        pointer->server = s; pointer->pointer = input->device;
        pointer->next = s->ui_pointers; s->ui_pointers = pointer;
        listen(&pointer->destroy, &input->device->events.destroy, ui_pointer_destroy);
    }
    if (pointer->count == sizeof(pointer->buttons) / sizeof(pointer->buttons[0])) {
        tomoe_log(LOG_ERROR, "tomoe: a pointer already holds %zu buttons; dropping a press of "
            "button %u", pointer->count, input->button);
        return true;
    }
    pointer->buttons[pointer->count].button = input->button;
    pointer->buttons[pointer->count++].consumed = consumed;
    if (!consumed) return false;
    pointer_release_client_buttons(s, input->time_msec);
    seat_pointer_notify_clear_focus(s->seat);
    if (input->button == 272) ui_pointer_buttons(s, s->ui_buttons | 1u);
    cursor_shape_set(s, s->ui_cursor_shape ? s->ui_cursor_shape : 1);
    if (input->button != 272 || !hit.command || !hit.callback_id) return true;
    uint32_t modifiers = input_modifier_mask(s);
    modifiers &= MOD_SHIFT | MOD_CTRL | MOD_ALT | MOD_LOGO;
    struct tomoe_event *event = policy_event_push(s, EV_UI);
    if (!event) return true;
    event->source_id = hit.source_id;
    event->binding_or_callback_id = hit.callback_id;
    event->button = input->button;
    event->modifiers = modifiers;
    event->fx = hit.x;
    event->fy = hit.y;
    event->str[0] = policy_event_cstring(s, hit.owner);
    event->str[1] = policy_event_cstring(s, hit.name);
    event->str[2] = policy_event_cstring(s, hit.output);
    event->str[3] = policy_event_cstring(s, hit.key);
    event->time_us = policy_event_cstring(s, hit.command);
    return true;
}
static void pointer_fields(struct tomoe *s, struct tomoe_event *event) {
    double x = s->pointer_x, y = s->pointer_y;
    screen_to_world(s, &x, &y);
    event->fx = x;
    event->fy = y;
    event->sx = s->pointer_x;
    event->sy = s->pointer_y;
}
static void pointer_binding_event(struct tomoe *s, const struct binding *binding,
        const char *command, uint32_t state, uint32_t code, double delta) {
    if (!binding || !command || !binding->active || s->stopping) return;
    struct surface *surface = NULL;
    double sx, sy;
    uint32_t id = physical_hit_test(s, s->pointer_x, s->pointer_y, &surface, &sx, &sy);
    struct tomoe_event *event = policy_event_push(s, EV_KEY);
    if (!event) return;
    event->flags |= POLICY_KEY_POINTER;
    event->id = find_window(s, id) ? id : 0;
    event->button = code;
    event->state = state;
    event->source_id = binding->source_id;
    event->binding_or_callback_id = binding->id;
    event->delta = delta;
    event->str[0] = policy_event_cstring(s, binding->owner);
    event->str[1] = policy_event_cstring(s, command);
    pointer_fields(s, event);
}
static struct binding *pointer_binding(struct tomoe *s, uint32_t code) {
    struct keymap_slot *keyboard = s->logical_keyboard ?
        &s->logical_keyboard->xkb : seat_get_keyboard(s->seat);
    uint32_t mods = keyboard ? keymap_slot_modifiers(keyboard) : 0;
    mods &= MOD_SHIFT | MOD_CTRL | MOD_ALT | MOD_LOGO;
    return binding_find(s, mods, code, NULL);
}
static bool pointer_binding_button(struct tomoe *s, struct pointer_button *input) {
    size_t count = s->pointer_latch_count;
    for (size_t i = 0; i < count; i++) {
        struct pointer_latch *latch = &s->pointer_latches[i];
        if (latch->button != input->button) continue;
        if (input->state == WL_POINTER_BUTTON_STATE_RELEASED) {
            if (latch->binding->active)
                pointer_binding_event(s, latch->binding, latch->binding->release,
                    POLICY_KEY_RELEASED, input->button, 0);
            binding_unref(latch->binding);
            *latch = s->pointer_latches[--s->pointer_latch_count];
        }
        return true;
    }
    if (input->state != WL_POINTER_BUTTON_STATE_PRESSED || s->grab_mode != 0 ||
            count == sizeof(s->pointer_latches) / sizeof(s->pointer_latches[0])) return false;
    struct binding *binding = pointer_binding(s, POINTER_BINDING + input->button);
    if (!binding) return false;
    binding_ref(binding);
    s->pointer_latches[s->pointer_latch_count++] =
        (struct pointer_latch){ .button = input->button, .binding = binding };
    pointer_binding_event(s, binding, binding->press, POLICY_KEY_PRESSED, input->button, 0);
    return true;
}
static bool pointer_binding_axis(struct tomoe *s, struct pointer_axis *event) {
    if (s->grab_mode != 0 || event->delta == 0) return false;
    bool vertical = event->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL;
    uint32_t code = SCROLL_BINDING + (vertical ? 0 : 2) + (event->delta > 0 ? 1 : 0);
    struct binding *binding = pointer_binding(s, code);
    if (!binding) return false;
    pointer_binding_event(s, binding, binding->press, POLICY_KEY_PRESSED, 0, event->delta);
    return true;
}

uint32_t input_modifier_mask(struct tomoe *s) {
    struct keymap_slot *keyboard = s->logical_keyboard ?
        &s->logical_keyboard->xkb : seat_get_keyboard(s->seat);
    return keyboard ? keymap_slot_modifiers(keyboard) : 0;
}

static void input_pointer_button_body(struct pointer_button *input) {
    struct tomoe *s = input->device->server;
    timing_input(s, s->grab_mode ? TIMING_DRAG : TIMING_POINTER);
    idle_notify_activity(s);
    input_stream_button(s, input->time_msec, input->button,
        input->state == WL_POINTER_BUTTON_STATE_PRESSED);
    if (!input->device->client && input->state == WL_POINTER_BUTTON_STATE_PRESSED)
        agent_human_input(s);
    if (input->state == WL_POINTER_BUTTON_STATE_PRESSED) {
        s->solo_mod_dirty = true;
        s->solo_mod_last = 0;
    }
    if (input->state == WL_POINTER_BUTTON_STATE_PRESSED) sound_play(s, SOUND_BUTTON);
    if (s->screenshot && !lock_active(s)) {
        screenshot_button(s, input->button, input->state == WL_POINTER_BUTTON_STATE_PRESSED);
        return;
    }
    if (s->grab_mode == 0) pointer_motion(s, input->time_msec, false);
    if (input->state == WL_POINTER_BUTTON_STATE_PRESSED) {
        double px = s->pointer_x, py = s->pointer_y;
        screen_to_world(s, &px, &py);
        s->press_world_x = pixel_round(px);
        s->press_world_y = pixel_round(py);
    } else {
        motion_drag_end(s);
    }
    if (lock_active(s)) {
        seat_pointer_notify_button(s->seat, input->time_msec, input->button, input->state);
        return;
    }
    if (ui_pointer_button(s, input)) return;
    if (pointer_binding_button(s, input)) return;
    uint32_t id = s->grab_id;
    if (s->grab_mode == 0) {
        struct surface *surface = NULL; double sx = 0, sy = 0;
        id = pointer_target(s, &surface, &sx, &sy);
        seat_pointer_notify_button(s->seat, input->time_msec, input->button, input->state);
    }
    uint32_t modifiers = input_modifier_mask(s);
    modifiers &= MOD_SHIFT | MOD_CTRL | MOD_ALT | MOD_LOGO;
    double x = s->pointer_x, y = s->pointer_y;
    if (find_window(s, id)) screen_to_world(s, &x, &y);
    struct tomoe_event *event = policy_event_push(s, EV_BUTTON);
    if (!event) return;
    event->id = id;
    event->button = input->button;
    event->state = input->state == WL_POINTER_BUTTON_STATE_PRESSED ?
        POLICY_KEY_PRESSED : POLICY_KEY_RELEASED;
    event->x = (uint32_t)pixel_round(x);
    event->y = (uint32_t)pixel_round(y);
    event->modifiers = modifiers;
}
static bool ui_scroll_deliver(struct tomoe *s, const struct pointer_axis *axis,
        const struct ui_hit *hit) {
    if (!hit || !hit->command || !hit->callback_id || axis->delta == 0) return false;
    struct tomoe_event *event = policy_event_push(s, EV_UI);
    if (!event) return false;
    event->source_id = hit->source_id;
    event->binding_or_callback_id = hit->callback_id;
    event->button = 0;
    event->modifiers = input_modifier_mask(s) & (MOD_SHIFT | MOD_CTRL | MOD_ALT | MOD_LOGO);
    event->delta = axis->delta;
    event->fx = hit->x;
    event->fy = hit->y;
    event->str[0] = policy_event_cstring(s, hit->owner);
    event->str[1] = policy_event_cstring(s, hit->name);
    event->str[2] = policy_event_cstring(s, hit->output);
    event->str[3] = policy_event_cstring(s, hit->key);
    event->time_us = policy_event_cstring(s, hit->command);
    return true;
}

static void input_pointer_axis_body(struct pointer_axis *event) {
    struct tomoe *s = event->device->server;
    s->solo_mod_dirty = true;
    s->solo_mod_last = 0;
    idle_notify_activity(s);
    if (s->grab_mode != 0) return;
    pointer_motion(s, event->time_msec, false);
    if (!lock_active(s)) {
        struct ui_hit hit;
        if (ui_hit_at(s, s->pointer_x, s->pointer_y, &hit) &&
                ui_scroll_deliver(s, event, &hit)) return;
    }
    if (!lock_active(s) && pointer_binding_axis(s, event)) return;
    seat_pointer_notify_axis(s->seat, event->time_msec, event->orientation,
        event->delta, event->delta_discrete, event->source, event->relative_direction);
}
void input_pointer_motion(struct pointer_motion *event) {
    budget_hot_enter("pointer");
    input_pointer_motion_body(event);
    budget_hot_leave();
}
void input_pointer_absolute(struct pointer_absolute *event) {
    budget_hot_enter("pointer");
    input_pointer_absolute_body(event);
    budget_hot_leave();
}
void input_pointer_button(struct pointer_button *input) {
    budget_hot_enter("pointer");
    input_pointer_button_body(input);
    budget_hot_leave();
}
void input_pointer_axis(struct pointer_axis *event) {
    budget_hot_enter("pointer");
    input_pointer_axis_body(event);
    budget_hot_leave();
}
void input_pointer_frame(struct input_device *device) {
    struct tomoe *s = device->server;
    budget_hot_enter("pointer");
    seat_pointer_notify_frame(s->seat);
    budget_hot_leave();
}
static void cursor_apply(struct tomoe *s) {
    struct surface *surface = s->cursor_surface;
    if (surface && surface->buffer)
        cursor_show(s, surface->buffer, s->cursor_hotspot_x, s->cursor_hotspot_y,
            (float)surface->current.scale);
    else
        cursor_show(s, NULL, 0, 0, 1);
}
void cursor_requested(struct tomoe *s, struct surface *surface, int32_t x, int32_t y) {
    if (s->cursor_surface) cursor_surface_destroy(&s->cursor_surface_destroy, NULL);
    bool was_hidden = s->cursor_hidden;
    s->cursor_surface = surface;
    s->cursor_hidden = !surface;
    s->cursor_hotspot_x = x;
    s->cursor_hotspot_y = y;
    if (surface) listen(&s->cursor_surface_destroy, &surface->events.destroy, cursor_surface_destroy);
    cursor_apply(s);
    pointer_sync_cursors(s);
    if (was_hidden && !s->cursor_hidden) cursor_trail_wake(s);
}
void cursor_committed(struct tomoe *s, struct surface *surface) {
    if (surface != s->cursor_surface) return;
    s->cursor_generation++;
    s->cursor_hotspot_x -= surface->current.dx;
    s->cursor_hotspot_y -= surface->current.dy;
    cursor_apply(s);
}
static int keyboard_binding_syms(struct logical_keyboard *keyboard,
        uint32_t keycode, const txkb_keysym_t **syms) {
    if (!keyboard || !keyboard->xkb.keymap || !keyboard->projection_state)
        return 0;
    txkb_layout_index_t layout = txkb_state_key_get_layout(
        keyboard->projection_state, keycode + 8);
    if (layout == TXKB_LAYOUT_INVALID) return 0;
    return txkb_keymap_key_get_syms_by_level(keyboard->xkb.keymap,
        keycode + 8, layout, 0, syms);
}

static txkb_keysym_t grab_typed_sym(struct tomoe *s, uint32_t keycode) {
    struct logical_keyboard *logical = s->logical_keyboard;
    if (!logical || !logical->xkb.xkb_state) return TXKB_KEY_NoSymbol;
    return txkb_state_key_get_one_sym(logical->xkb.xkb_state, keycode + 8);
}

static void grab_event(struct keyboard *keyboard, uint32_t keycode, txkb_keysym_t sym,
        bool repeat) {
    struct tomoe *s = keyboard->server;
    txkb_keysym_t typed = grab_typed_sym(s, keycode);
    if (typed == TXKB_KEY_NoSymbol) typed = sym;
    char name[64] = "";
    if (txkb_keysym_get_name(typed, name, sizeof(name)) <= 0) name[0] = 0;
    char utf8[32] = "";
    if (txkb_keysym_to_utf8(typed, utf8, sizeof(utf8)) < 0) utf8[0] = 0;
    struct tomoe_event *event = policy_event_push(s, EV_KEY);
    if (!event) return;
    event->flags |= POLICY_KEY_KEYSYM;
    if (repeat) event->flags |= POLICY_KEY_REPEAT;
    event->keycode = keycode;
    event->state = POLICY_KEY_PRESSED;
    event->modifiers = input_modifier_mask(s) & (MOD_SHIFT | MOD_CTRL | MOD_ALT | MOD_LOGO);
    event->source_id = s->grab_source;
    event->time_us = keyboard->id;
    event->str[0] = policy_event_cstring(s, s->grab_owner);
    event->str[1] = policy_event_cstring(s, s->grab_otherwise);
    event->str[2] = policy_event_cstring(s, name);
    event->str[3] = policy_event_cstring(s, utf8);
}

static int grab_repeat_fire(void *data) {
    struct tomoe *s = data;
    struct keyboard *k = s->grab_repeat_kbd;
    if (!k || !s->grab_owner || !s->grab_repeat_keycode) {
        grab_repeat_cancel(s);
        return 0;
    }
    struct logical_keyboard *logical = s->logical_keyboard;
    const txkb_keysym_t *syms = NULL;
    int count = keyboard_binding_syms(logical, s->grab_repeat_keycode, &syms);
    uint32_t keycode = s->grab_repeat_keycode;
    txkb_keysym_t sym = count > 0 ? syms[0] : grab_typed_sym(s, keycode);
    if (sym != TXKB_KEY_NoSymbol) grab_event(k, keycode, sym, true);
    int rate = k->xkb.repeat_info.rate > 0 ? k->xkb.repeat_info.rate : 30;
    wl_event_source_timer_update(s->grab_repeat_timer, 1000 / rate);
    return 0;
}

static void grab_repeat_cancel(struct tomoe *s) {
    if (!s) return;
    if (s->grab_repeat_timer)
        wl_event_source_timer_update(s->grab_repeat_timer, 0);
    s->grab_repeat_keycode = 0;
    s->grab_repeat_kbd = NULL;
}

static void grab_repeat_arm(struct tomoe *s, struct keyboard *k, uint32_t keycode) {
    if (!s || !k) return;
    if (!s->grab_repeat_timer) {
        struct wl_event_loop *loop = wl_display_get_event_loop(s->display);
        s->grab_repeat_timer = wl_event_loop_add_timer(loop, grab_repeat_fire, s);
        if (!s->grab_repeat_timer) return;
    }
    s->grab_repeat_kbd = k;
    s->grab_repeat_keycode = keycode;
    int delay = k->xkb.repeat_info.delay > 0 ? k->xkb.repeat_info.delay : 300;
    wl_event_source_timer_update(s->grab_repeat_timer, delay);
}
static void binding_event(struct keyboard *keyboard, const struct binding *binding,
        const char *command, uint32_t state, uint32_t keycode) {
    if (!binding || !command || !binding->active) return;
    struct tomoe *s = keyboard->server;
    if (s->stopping) return;
    struct tomoe_event *event = policy_event_push(s, EV_KEY);
    if (!event) return;
    event->keycode = keycode;
    event->state = state;
    event->source_id = binding->source_id;
    event->binding_or_callback_id = binding->id;
    event->time_us = keyboard->id;
    event->str[0] = policy_event_cstring(s, binding->owner);
    event->str[1] = policy_event_cstring(s, command);
    pointer_fields(s, event);
}

static bool keyboard_has_unconsumed(struct tomoe *s,
        const struct keyboard *ignore, uint32_t keycode) {
    if (!s || keycode >= TOMOE_KEYCODE_COUNT) return false;
    struct wl_client *owner = ignore ? ignore->owner : NULL;
    struct keyboard *keyboard;
    wl_list_for_each(keyboard, &s->keyboards, link) {
        if (keyboard == ignore || keyboard->owner != owner) continue;
        if (keyboard->pressed[keycode] &&
                !keyboard->latches[keycode].consumed) return true;
    }
    return false;
}

size_t keyboard_pressed(struct tomoe *s, uint32_t *keys) {
    size_t count = 0;
    for (uint32_t code = 0; code < TOMOE_KEYCODE_COUNT; code++)
        if (keyboard_has_unconsumed(s, NULL, code)) keys[count++] = code;
    return count;
}

static void keyboard_shadow_key(struct keyboard *keyboard,
        const struct key_input *input) {
    if (!keyboard || !keyboard->shadow_state || !input ||
            input->keycode >= TOMOE_KEYCODE_COUNT) return;
    enum txkb_key_direction direction =
        input->state == WL_KEYBOARD_KEY_STATE_PRESSED ? TXKB_KEY_DOWN :
        TXKB_KEY_UP;
    if (input->state != WL_KEYBOARD_KEY_STATE_PRESSED &&
            input->state != WL_KEYBOARD_KEY_STATE_RELEASED) return;
    txkb_state_update_key(keyboard->shadow_state,
        (txkb_keycode_t)input->keycode + 8, direction);
    keyboard_shadow_refresh(keyboard);
}

static void logical_external_modifiers(struct tomoe *s, struct keyboard *source,
        const struct keyboard_modifiers *old,
        const struct keyboard_modifiers *incoming) {
    if (!s || !source || !incoming) return;
    if (old->depressed != incoming->depressed)
        source->explicit_depressed = incoming->depressed;

    if (s->logical_keyboard && s->logical_keyboard->xkb.xkb_state) {
        txkb_mod_mask_t latched_affect = old->latched ^ incoming->latched;
        txkb_mod_mask_t locked_affect = old->locked ^ incoming->locked;
        bool group_changed = old->group != incoming->group;
        if (latched_affect || locked_affect || group_changed) {
            txkb_state_update_latched_locked(
                s->logical_keyboard->xkb.xkb_state,
                latched_affect, incoming->latched, false, 0,
                locked_affect, incoming->locked,
                group_changed, (int32_t)incoming->group);
        }
    }
    logical_refresh(s, true);
}

static void logical_key_event_done(struct tomoe *s, uint32_t keycode,
        enum wl_keyboard_key_state state, bool first, bool last) {
    if (first || last)
        logical_key_transition(s, keycode, state);
}

static bool keyboard_left(uint32_t keycode) {
    static const uint32_t left_keys[] = {
        1, 2, 3, 4, 5, 6, 7, 15, 16, 17, 18, 19, 20, 29, 30, 31, 32, 33,
        34, 41, 42, 44, 45, 46, 47, 48, 56, 58, 125,
    };
    for (size_t i = 0; i < sizeof(left_keys) / sizeof(left_keys[0]); i++)
        if (left_keys[i] == keycode) return true;
    return false;
}

static void keyboard_activity(struct tomoe *s, uint32_t keycode) {
    struct tomoe_event *event = policy_event_push(s, EV_ACTIVITY);
    if (!event) return;
    event->id = keyboard_left(keycode) ? 0 : 1;
}

static void input_key_body(struct input_device *device, uint32_t time_msec, uint32_t keycode,
        uint32_t state) {
    struct keyboard *k = device->keyboard;
    if (!k) return;
    const struct key_input *input = &(struct key_input){ time_msec, keycode, state };
    struct tomoe *s = k->server;
    if (state == WL_KEYBOARD_KEY_STATE_PRESSED) timing_input(s, TIMING_KEY);
    if (device->libinput && keycode < TOMOE_KEYCODE_COUNT && k->xkb.xkb_state) {
        txkb_state_update_key(k->xkb.xkb_state, keycode + 8,
            state == WL_KEYBOARD_KEY_STATE_PRESSED ? TXKB_KEY_DOWN : TXKB_KEY_UP);
        k->xkb.modifiers = keyboard_modifiers_from_state(k->xkb.xkb_state);
    }
    idle_notify_activity(s);
    if (s->input_stream) {
        txkb_keysym_t stream_sym = s->logical_keyboard && s->logical_keyboard->xkb.xkb_state ?
            txkb_state_key_get_one_sym(s->logical_keyboard->xkb.xkb_state,
                input->keycode + 8) : TXKB_KEY_NoSymbol;
        input_stream_key(s, input->time_msec, input->keycode, stream_sym,
            input->state == WL_KEYBOARD_KEY_STATE_PRESSED);
    }
    if (input->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
        sound_play(s, SOUND_KEY);
        keyboard_activity(s, input->keycode);
    }
    bool tracked = input->keycode < TOMOE_KEYCODE_COUNT;

    bool was_pressed = tracked && k->pressed[input->keycode];
    bool first_global = false, last_global = false;
    if (tracked) {
        if (input->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
            if (was_pressed) return;
            first_global = !keyboard_has_pressed(s, k, input->keycode);
            k->pressed[input->keycode] = true;
        } else if (input->state == WL_KEYBOARD_KEY_STATE_RELEASED) {
            if (!was_pressed) return;
            k->pressed[input->keycode] = false;
            last_global = !keyboard_has_pressed(s, k, input->keycode);
        }
    }

    keyboard_shadow_key(k, input);

    if (input->keycode < sizeof(k->latches) / sizeof(k->latches[0]) &&
            k->latches[input->keycode].consumed) {
        struct binding_latch *latch = &k->latches[input->keycode];
        if (input->state == WL_KEYBOARD_KEY_STATE_RELEASED) {
            if (s->screenshot) screenshot_key_up(s, input->keycode);
            struct binding *binding = latch->binding;
            if (binding && binding->active)
                binding_event(k, binding, binding->release, POLICY_KEY_RELEASED, input->keycode);
            binding_unref(binding);
            latch->binding = NULL;
            latch->consumed = false;
        }
        logical_key_event_done(s, input->keycode, input->state,
            first_global, last_global);
        return;
    }
    if (ime_key(device, input->time_msec, input->keycode, input->state)) {
        logical_key_event_done(s, input->keycode, input->state, first_global, last_global);
        return;
    }

    struct logical_keyboard *logical = s->logical_keyboard;
    bool physical = !k->device->client;
    bool privileged = physical || tomoe_test_flag("virtual-bindings");
    if (physical && input->state == WL_KEYBOARD_KEY_STATE_PRESSED)
        agent_human_input(s);
    const txkb_keysym_t *syms = NULL;
    if (physical && input->state == WL_KEYBOARD_KEY_STATE_PRESSED && tracked && logical && logical->xkb.xkb_state) {
        int raw = txkb_state_key_get_syms(logical->xkb.xkb_state, input->keycode + 8, &syms);
        for (int i = 0; i < raw; i++) {
            if (syms[i] < TXKB_KEY_XF86Switch_VT_1 || syms[i] > TXKB_KEY_XF86Switch_VT_12) continue;
            if (s->session) session_change_vt(s, syms[i] - TXKB_KEY_XF86Switch_VT_1 + 1);
            k->latches[input->keycode].consumed = true;
            logical_key_event_done(s, input->keycode, input->state, first_global, last_global);
            return;
        }
    }
    int count = keyboard_binding_syms(logical, input->keycode, &syms);
    uint32_t mods = (physical && logical) ? keymap_slot_modifiers(&logical->xkb) :
        keymap_slot_modifiers(&k->xkb);
    mods &= MOD_SHIFT | MOD_CTRL |
        MOD_ALT | MOD_LOGO;
    if (physical && input->state == WL_KEYBOARD_KEY_STATE_PRESSED && tracked &&
            (mods & (MOD_CTRL | MOD_ALT | MOD_LOGO)) == (MOD_CTRL | MOD_ALT | MOD_LOGO)) {
        for (int i = 0; i < count; i++) {
            if (syms[i] != TXKB_KEY_BackSpace) continue;
            k->latches[input->keycode].consumed = true;
            tomoe_panic(s);
            return;
        }
    }
    if (privileged && s->screenshot && tracked && !lock_active(s)) {
        if (input->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
            txkb_keysym_t typed = logical && logical->xkb.xkb_state ?
                txkb_state_key_get_one_sym(logical->xkb.xkb_state, input->keycode + 8) :
                TXKB_KEY_NoSymbol;
            k->latches[input->keycode].consumed = true;
            if (count) screenshot_key(s, syms[0], typed, mods, true, input->keycode);
        } else {
            screenshot_key_up(s, input->keycode);
        }
        logical_key_event_done(s, input->keycode, input->state, first_global, last_global);
        return;
    }
    if (privileged && input->state == WL_KEYBOARD_KEY_STATE_PRESSED && tracked && !lock_active(s) &&
            !shortcuts_inhibited(s) && !policy_link_up(s)) {
        struct binding *b = NULL;
        for (int i = 0; i < count; i++) {
            struct binding *candidate = binding_find(s, mods, syms[i], NULL);
            if (candidate && (!b || candidate->order > b->order)) b = candidate;
        }
        if (b && (policy_link_floor(s, b->press) || !s->policy_accepting)) {
            k->latches[input->keycode].consumed = true;
            logical_key_event_done(s, input->keycode, input->state, first_global, last_global);
            return;
        }
    }
    if (privileged && s->grab_owner && tracked && !lock_active(s) && !shortcuts_inhibited(s)) {
        if (input->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
            struct binding_latch *latch = &k->latches[input->keycode];
            latch->consumed = true;
            struct binding *match = NULL;
            for (int exact = 1; exact >= 0 && !match; exact--) {
                struct binding *b;
                wl_list_for_each(b, &s->bindings, link) {
                    if (!b->active || strcmp(b->owner, s->grab_owner) != 0 ||
                            (exact && b->modifiers != mods)) continue;
                    for (int i = 0; i < count; i++)
                        if (txkb_keysym_to_lower(syms[i]) == b->keysym) { match = b; break; }
                    if (match) break;
                }
            }
            grab_repeat_cancel(s);
            if (match) {
                binding_ref(match);
                latch->binding = match;
                binding_event(k, match, match->press, POLICY_KEY_PRESSED, input->keycode);
            } else if (s->grab_otherwise && count && !((syms[0] >= TXKB_KEY_Shift_L && syms[0] <= TXKB_KEY_Hyper_R) ||
                    (syms[0] >= TXKB_KEY_ISO_Lock && syms[0] <= TXKB_KEY_ISO_Level5_Lock))) {
                grab_event(k, input->keycode, syms[0], false);
                grab_repeat_arm(s, k, input->keycode);
            }
        } else if (s->grab_repeat_keycode == input->keycode) {
            grab_repeat_cancel(s);
        }
        logical_key_event_done(s, input->keycode, input->state, first_global, last_global);
        return;
    }
    if (privileged && tracked && !lock_active(s) && !shortcuts_inhibited(s)) {
        int sm = count > 0 ? solo_mod_for_sym(syms[0]) : 0;
        uint32_t self_mod = sm == 1 ? MOD_LOGO : sm == 2 ? MOD_ALT :
            sm == 3 ? MOD_CTRL : sm == 4 ? MOD_SHIFT : 0;
        if (input->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
            if (sm > 0 && (mods & ~self_mod) == 0 && s->solo_mod_active == 0) {
                s->solo_mod_active = sm;
                s->solo_mod_dirty = false;
            } else {
                s->solo_mod_dirty = true;
                s->solo_mod_last = 0;
            }
        } else if (input->state == WL_KEYBOARD_KEY_STATE_RELEASED && sm > 0 && s->solo_mod_active == sm) {
            bool clean = !s->solo_mod_dirty;
            s->solo_mod_active = 0;
            s->solo_mod_dirty = false;
            if (clean) {
                uint64_t now_ms = (uint64_t)(monotonic_ns() / 1000000);
                if (s->solo_mod_last == sm && now_ms >= s->solo_mod_last_ms &&
                        (now_ms - s->solo_mod_last_ms) <= 340) {
                    s->solo_mod_last = 0;
                    s->solo_mod_last_ms = 0;
                    struct binding *db = binding_find(s, 0, DOUBLE_TAP_BINDING + (uint32_t)(sm - 1), NULL);
                    if (db) binding_event(k, db, db->press, POLICY_KEY_PRESSED, input->keycode);
                } else {
                    s->solo_mod_last = sm;
                    s->solo_mod_last_ms = now_ms;
                }
            } else {
                s->solo_mod_last = 0;
            }
        }
    }
    if (privileged && input->state == WL_KEYBOARD_KEY_STATE_PRESSED && tracked && !lock_active(s) && !shortcuts_inhibited(s)) {
        struct binding *b = NULL;
        for (int i = 0; i < count; i++) {
            struct binding *candidate = binding_find(s, mods, syms[i], NULL);
            if (candidate && (!b || candidate->order > b->order)) b = candidate;
        }
        if (b) {
            struct binding_latch *latch = &k->latches[input->keycode];
            binding_ref(b);
            latch->binding = b;
            latch->consumed = true;
            binding_event(k, b, b->press, POLICY_KEY_PRESSED, input->keycode);
            logical_key_event_done(s, input->keycode, input->state,
                first_global, last_global);
            return;
        }
    }
    if (k->owner == NULL) {
        if (tracked && input->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
            bool duplicate = keyboard_has_unconsumed(s, k, input->keycode);
            if (!duplicate && logical)
                seat_keyboard_notify_key(s->seat, input->time_msec,
                    input->keycode, input->state);
        } else if (tracked && input->state == WL_KEYBOARD_KEY_STATE_RELEASED) {
            bool held_elsewhere = keyboard_has_unconsumed(s, k, input->keycode);
            if (!held_elsewhere && logical)
                seat_keyboard_notify_key(s->seat, input->time_msec,
                    input->keycode, input->state);
        } else if (logical) {
            seat_keyboard_notify_key(s->seat, input->time_msec,
                input->keycode, input->state);
        }
        logical_key_event_done(s, input->keycode, input->state,
            first_global, last_global);
    }
}

void input_key(struct input_device *device, uint32_t time_msec, uint32_t keycode,
        uint32_t state) {
    budget_hot_enter("keyboard");
    input_key_body(device, time_msec, keycode, state);
    budget_hot_leave();
}

static void input_modifiers_body(struct input_device *device,
        const struct keyboard_modifiers *snapshot) {
    struct keyboard *k = device->keyboard;
    if (!k) return;
    struct keyboard_modifiers incoming = *snapshot;
    if (k->xkb.xkb_state) {
        txkb_state_update_mask(k->xkb.xkb_state, incoming.depressed, incoming.latched,
            incoming.locked, 0, 0, incoming.group);
        k->xkb.modifiers = keyboard_modifiers_from_state(k->xkb.xkb_state);
    }
    if (keyboard_modifiers_equal(&incoming, &k->shadow_modifiers)) return;
    struct keyboard_modifiers old = k->shadow_modifiers;
    if (k->shadow_state) {
        txkb_mod_mask_t latched_affect = old.latched ^ incoming.latched;
        txkb_mod_mask_t locked_affect = old.locked ^ incoming.locked;
        bool group_changed = old.group != incoming.group;
        if (latched_affect || locked_affect || group_changed)
            txkb_state_update_latched_locked(k->shadow_state,
                latched_affect, incoming.latched, false, 0,
                locked_affect, incoming.locked,
                group_changed, (int32_t)incoming.group);
    }
    if (old.depressed != incoming.depressed)
        k->explicit_depressed = incoming.depressed;
    keyboard_shadow_refresh(k);
    logical_external_modifiers(k->server, k, &old, &incoming);
}

void input_modifiers(struct input_device *device, const struct keyboard_modifiers *snapshot) {
    budget_hot_enter("keyboard");
    input_modifiers_body(device, snapshot);
    budget_hot_leave();
}

static void capabilities(struct tomoe *s) {
    bool keyboard = s->logical_keyboard != NULL || !wl_list_empty(&s->keyboards);
    seat_set_capabilities(s->seat, WL_SEAT_CAPABILITY_POINTER |
        (keyboard ? WL_SEAT_CAPABILITY_KEYBOARD : 0));
    if (keyboard) update_keyboard_focus(s);
}
static void keyboard_latches_finish(struct keyboard *keyboard) {
    struct tomoe *s = keyboard->server;
    uint32_t release_time = 0;
    bool have_release_time = false;
    for (size_t code = 0; code < sizeof(keyboard->latches) /
            sizeof(keyboard->latches[0]); code++) {
        struct binding_latch *latch = &keyboard->latches[code];
        struct binding *binding = latch->binding;
        bool was_pressed = keyboard->pressed[code];
        bool consumed = latch->consumed;
        if (consumed && binding && binding->active)
            binding_event(keyboard, binding, binding->release, POLICY_KEY_RELEASED, code);
        keyboard->pressed[code] = false;
        bool last_global = was_pressed && !keyboard_has_pressed(s, keyboard,
            (uint32_t)code);
        bool last_unconsumed = was_pressed &&
            !keyboard_has_unconsumed(s, keyboard, (uint32_t)code);
        if (was_pressed && last_global)
            logical_key_transition(s, (uint32_t)code,
                WL_KEYBOARD_KEY_STATE_RELEASED);
        if (!s->stopping && was_pressed && !consumed && last_unconsumed &&
                s->logical_keyboard &&
                seat_get_keyboard(s->seat) == &s->logical_keyboard->xkb) {
            if (!have_release_time) {
                struct timespec now;
                clock_gettime(CLOCK_MONOTONIC, &now);
                release_time = (uint32_t)(now.tv_sec * 1000u +
                    now.tv_nsec / 1000000u);
                have_release_time = true;
            }
            seat_keyboard_notify_key(s->seat, release_time, (uint32_t)code,
                WL_KEYBOARD_KEY_STATE_RELEASED);
        }
        binding_unref(binding);
        latch->binding = NULL;
        latch->consumed = false;
    }
}

static void keyboard_destroy(struct wl_listener *listener, void *data) {
    struct keyboard *k = wl_container_of(listener, k, destroy);
    struct tomoe *s = k->server;
    detach(&k->destroy);
    if (s->grab_repeat_kbd == k) grab_repeat_cancel(s);
    keyboard_latches_finish(k);
    wl_list_remove(&k->link);
    txkb_state_unref(k->shadow_state);
    k->shadow_state = NULL;
    keymap_slot_finish(&k->xkb);
    k->device->keyboard = NULL;
    free(k);
    if (wl_list_empty(&s->keyboards))
        seat_set_keyboard(s->seat, NULL);
    else if (s->logical_keyboard &&
            seat_get_keyboard(s->seat) != &s->logical_keyboard->xkb)
        seat_set_keyboard(s->seat, &s->logical_keyboard->xkb);
    logical_refresh(s, true);
    capabilities(s);
}

void input_add(struct tomoe *s, struct input_device *device) {
    if (!(device->caps & INPUT_KEYBOARD)) return;
    struct keyboard *k = calloc(1, sizeof(*k));
    if (!k) { fail(s, "keyboard allocation failed"); return; }
    k->server = s;
    k->device = device;
    k->owner = device->client;
    k->xkb.keymap_fd = -1;
    bool ok = s->keyboard_profile && s->keyboard_profile->keymap &&
        keymap_slot_set(&k->xkb, s->keyboard_profile->keymap);
    if (!ok) { free(k); fail(s, "keyboard keymap failed"); return; }
    k->shadow_state = txkb_state_new(k->xkb.keymap);
    if (!k->shadow_state) {
        keymap_slot_finish(&k->xkb);
        free(k);
        fail(s, "keyboard shadow state failed");
        return;
    }
    keyboard_replay_state(k->pressed, k->shadow_state);
    keyboard_shadow_refresh(k);
    if (!next_device_id(s, &k->id)) {
        tomoe_log(LOG_ERROR, "tomoe: keyboard device IDs exhausted");
        txkb_state_unref(k->shadow_state);
        keymap_slot_finish(&k->xkb);
        free(k);
        fail(s, "keyboard device IDs exhausted");
        return;
    }
    k->xkb.repeat_info.rate = s->keyboard_profile->repeat_rate;
    k->xkb.repeat_info.delay = s->keyboard_profile->repeat_delay;
    wl_list_insert(&s->keyboards, &k->link);
    device->keyboard = k;
    listen(&k->destroy, &device->events.destroy, keyboard_destroy);

    for (size_t code = 0; code < TOMOE_KEYCODE_COUNT; code++) {
        if (k->pressed[code] && !keyboard_has_pressed(s, k, (uint32_t)code))
            logical_key_transition(s, (uint32_t)code,
                WL_KEYBOARD_KEY_STATE_PRESSED);
    }
    if (s->logical_keyboard &&
            seat_get_keyboard(s->seat) != &s->logical_keyboard->xkb)
        seat_set_keyboard(s->seat, &s->logical_keyboard->xkb);
    capabilities(s);
}
void input_listen(struct tomoe *s) {
    struct keyboard_profile *profile = keyboard_profile_prepare(s, NULL, NULL,
        NULL, NULL, NULL, 0, 0);
    if (!profile || !keyboard_logical_init(s, profile->keymap, 0, 0)) {
        keyboard_profile_finish(profile);
        fail(s, "default keyboard keymap failed");
        return;
    }
    s->keyboard_profile = profile;
    if (s->logical_keyboard) seat_set_keyboard(s->seat, &s->logical_keyboard->xkb);
    capabilities(s);
}

struct keymap_slot *input_logical_keymap(struct tomoe *s) {
    return s && s->logical_keyboard ? &s->logical_keyboard->xkb : NULL;
}

void input_release_all(struct tomoe *s) {
    if (!s) return;
    struct keyboard *k;
    wl_list_for_each(k, &s->keyboards, link) keyboard_latches_finish(k);
    pointer_release_client_buttons(s, 0);
    ui_input_finish(s);
    memset(s->pointer_latches, 0, sizeof(s->pointer_latches));
}

void tomoe_panic(struct tomoe *s) {
    if (!s) return;
    agent_unlease_reason(s, "panic");
    grab_clear(s);
    seat_pointer_end_grab(s->seat);
    seat_keyboard_end_grab(s->seat);
    input_release_all(s);
    ime_reset(s);
    if (tomoe_test_flag("panic-capture")) capture_lock(s);
    update_keyboard_focus(s);
    pointer_refresh(s);
    schedule_scene(s);
}
