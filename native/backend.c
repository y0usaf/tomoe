#include "internal.h"
#include "ui.h"
#include "fttext.h"

#include <fcntl.h>
#include <malloc.h>
#include <signal.h>
#include <unistd.h>

static char *selected_backend;

void tomoe_select_backend(const char *kind) {
    char *copy = strdup(kind);
    if (!copy) return;
    free(selected_backend);
    selected_backend = copy;
}

static int backend_open(struct tomoe *s) {
    const char *kind = selected_backend;
    if (kind && !strcmp(kind, "headless")) {
        s->backend = SCREEN_HEADLESS;
        return -1;
    }
    if (kind && !strcmp(kind, "nested")) {
        s->backend = SCREEN_NESTED;
        return nested_create(s);
    }
    s->backend = SCREEN_DRM;
    if (!session_create(s)) return -2;
    int fd = kms_create(s);
    return fd < 0 ? -2 : fd;
}

static bool backend_start(struct tomoe *s) {
    if (s->backend == SCREEN_HEADLESS) return headless_start(s);
    if (s->backend == SCREEN_NESTED) return nested_start(s);
    kms_start(s);
    return true;
}
int tomoe_abi_version(void) { return 46; }

void tomoe_trim_heap(void) {
    malloc_trim(0);
}

static void wayland_log(const char *fmt, va_list args) {
    char line[512];
    vsnprintf(line, sizeof(line), fmt, args);
    line[strcspn(line, "\n")] = '\0';
    tomoe_log(LOG_ERROR, "wayland: %s", line);
}
static bool create_scene_trees(struct tomoe *s) {
    s->layer_tree[ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND] = node_create(s->scene);
    s->layer_tree[ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM] = node_create(s->scene);
    s->window_tree = node_create(s->scene);
    s->layer_tree[ZWLR_LAYER_SHELL_V1_LAYER_TOP] = node_create(s->scene);
    s->fullscreen_tree = node_create(s->scene);
    s->popup_tree = node_create(s->scene);
    s->layer_tree[ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY] = node_create(s->scene);
    s->drag_icon_tree = node_create(s->scene);
    for (int i = 0; i < 4; i++) {
        if (!s->layer_tree[i]) return false;
    }
    return s->window_tree && s->fullscreen_tree && s->popup_tree && s->drag_icon_tree;
}
static int upload_trim(void *data) {
    struct tomoe *s = data;
    render_upload_trim(s->renderer);
    return 0;
}

static int idle_trim_fire(void *data) {
    struct tomoe *s = data;
    if (s->idle_activity != s->idle_trim_seen) {
        s->idle_trim_seen = s->idle_activity;
        if (s->renderer) render_active_trim(s->renderer);
        fte_trim();
        struct mallinfo2 heap = mallinfo2();
        if (heap.fordblks > (2u << 20)) malloc_trim(0);
        s->idle_trim_armed = wl_event_source_timer_update(s->idle_trim, IDLE_TRIM_MS) == 0;
        return 0;
    }
    s->idle_trim_armed = false;
    bool settled = !s->renderer || render_idle_trim(s->renderer);
    ui_trim(s);
    fte_trim();
    malloc_trim(0);
    if (!settled && s->idle_trim)
        s->idle_trim_armed = wl_event_source_timer_update(s->idle_trim, IDLE_TRIM_MS) == 0;
    return 0;
}

void tomoe_note_activity(struct tomoe *s) {
    if (!s || !s->idle_trim) return;
    s->idle_activity++;
    if (!s->idle_trim_armed) {
        s->idle_trim_seen = s->idle_activity;
        s->idle_trim_armed = wl_event_source_timer_update(s->idle_trim, IDLE_TRIM_MS) == 0;
    }
}

static int upload_ready(int fd, uint32_t mask, void *data) {
    (void)fd;
    (void)mask;
    struct tomoe *s = data;
    render_upload_drain(s->renderer);
    if (s->upload_trim) wl_event_source_timer_update(s->upload_trim, UPLOAD_TRIM_MS);
    return 0;
}

struct tomoe *tomoe_create(const char *socket_name) {
    log_verbosity = getenv("TOMOE_DEBUG") ? LOG_DEBUG : LOG_WARNING;
    wl_log_set_handler_server(wayland_log);
    mallopt(M_MMAP_THRESHOLD, 128 * 1024);
    signal(SIGPIPE, SIG_IGN);
    struct tomoe *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->input_at = animation_now();
    s->settings.shader_hold = 3.0;
    wl_list_init(&s->windows); wl_list_init(&s->ghosts); wl_list_init(&s->layers); wl_list_init(&s->outputs);
    wl_list_init(&s->keyboards); wl_list_init(&s->input_devices); wl_list_init(&s->bindings);
    wl_list_init(&s->activation_tokens);
    wl_list_init(&s->surfaces);
    wl_list_init(&s->feedbacks);
    wl_list_init(&s->decorations);
    wl_list_init(&s->constraints);
    wl_list_init(&s->relative_pointers);
    wl_list_init(&s->lock_surfaces);
    wl_list_init(&s->foreigns);
    wl_list_init(&s->foreign_managers);
    wl_list_init(&s->foreign_lists);
    wl_list_init(&s->virtual_pointers);
    wl_list_init(&s->background_effects);
    wl_list_init(&s->copy_frames);
    wl_list_init(&s->copy_damage);
    wl_list_init(&s->capture_sessions);
    wl_list_init(&s->capture_pending);
    wl_list_init(&s->cursor_sessions);
    s->capture_watch_fail = tomoe_test_flag("capture-watch-fail");
    wl_list_init(&s->idle_notifications);
    wl_list_init(&s->idle_inhibitors);
    wl_list_init(&s->gammas);
    wl_list_init(&s->drm_lease_devices);
    wl_list_init(&s->drm_lease_offers);
    wl_list_init(&s->drm_leases);
    timing_init();
    wl_list_init(&s->powers);
    wl_list_init(&s->power_off_names);
    wl_list_init(&s->tearings);
    wl_list_init(&s->activation_pending);
    wl_list_init(&s->libinput_fds);
    s->next_binding_id = 1;
    s->next_device_id = 1;
    s->next_output_id = 1;
    s->next_ui_callback_id = 1;
    s->view_zoom = 1.0;
    s->cursor_motion.current[0] = s->cursor_motion.current[3] = 1;
    s->cursor_motion.target[0] = s->cursor_motion.target[3] = 1;
    s->cursor_motion.shake = 1;
    settings_clear(&s->settings);
    s->display = wl_display_create();
    if (!s->display) goto failed;
    int drm_fd = backend_open(s);
    if (drm_fd == -2) goto failed;
    s->renderer = render_create(drm_fd);
    if (s->backend == SCREEN_NESTED && drm_fd >= 0) close(drm_fd);
    if (!s->renderer || !effects_create(s) || !buffers_listen(s)) goto failed;
    {
        struct wl_event_loop *loop = wl_display_get_event_loop(s->display);
        s->idle_trim = wl_event_loop_add_timer(loop, idle_trim_fire, s);
        if (render_upload_fd(s->renderer) >= 0) {
            s->upload_source = wl_event_loop_add_fd(loop, render_upload_fd(s->renderer),
                WL_EVENT_READABLE, upload_ready, s);
            s->upload_trim = wl_event_loop_add_timer(loop, upload_trim, s);
        }
    }
    if (!capture_listen(s)) goto failed;
    if (!surfaces_listen(s)) goto failed;
    s->scene = node_create(NULL);
    if (!s->scene || !screens_listen(s)) goto failed;
    if (!create_scene_trees(s)) goto failed;
    s->seat = seat_create(s);
    s->ai_seat = s->seat ? seat_create_named(s, "seat-ai") : NULL;
    if (!s->seat || !s->ai_seat ||
            !selection_listen(s) || !activation_listen(s) || !xdg_shell_listen(s) ||
            !layer_shell_listen(s)) goto failed;
    input_listen(s);
    if (!libinput_listen(s)) goto failed;
    if (!virtual_input_listen(s) || !protocols_listen(s) || !lock_listen(s) ||
            !background_effects_listen(s) || !xwayland_listen(s)) goto failed;
    if (wl_display_add_socket(s->display, socket_name) < 0) goto failed;
    s->running = true;
    if (!backend_start(s) || s->failed) goto failed;
    tomoe_note_activity(s);
    return s;
failed:
    tomoe_log(LOG_ERROR, "tomoe: backend startup failed");
    tomoe_destroy(s);
    return NULL;
}
int tomoe_step(struct tomoe *s, int timeout_ms) {
    if (s->failed) return -1;
    if (!s->running) return 1;
    struct wl_event_loop *loop = wl_display_get_event_loop(s->display);
    wl_event_loop_set_clock(loop, timing_enabled);
    wl_event_loop_set_wake(loop, timing_turn_boundary, s);
    if (s->renderer) render_retire_fences(s->renderer);
    timing_turn_mark(STAGE_RETIRE);
    if (s->outputs_deferred && !render_frames_held(s->renderer)) {
        s->outputs_deferred = false;
        const char *error = tomoe_outputs_apply(s);
        if (error) tomoe_log(LOG_ERROR, "tomoe: %s", error);
    }
    timing_turn_mark(STAGE_OUTPUTS);
    refresh_scene(s);
    timing_turn_mark(STAGE_SCENE);
    screens_frame_after_events(s);
    timing_turn_mark(STAGE_FRAME);
    wl_display_flush_clients(s->display);
    timing_turn_mark(STAGE_FLUSH);
    screens_idle_frames(s);
    timing_turn_mark(STAGE_IDLE_FRAMES);
    int status = wl_event_loop_dispatch(loop, timeout_ms);
    timing_turn_mark(STAGE_DISPATCH);
    if (status < 0 && errno != EINTR) return -1;
    keyboard_sync_leds(s);
    refresh_scene(s);
    idle_refresh(s);
    foreign_toplevels_refresh(s);
    lock_refresh(s);
    screens_idle_frames(s);
    wl_display_flush_clients(s->display);
    timing_turn_mark(STAGE_STEP_POST);
    return s->failed ? -1 : (s->running ? 0 : 1);
}
void tomoe_destroy(struct tomoe *s) {
    if (!s) return;
    s->stopping = true;
    xwayland_finish(s);
    sound_finish(s);
    finish_captures(s);
    presentation_finish(s);
    lock_finish(s);
    screenshot_finish(s);
    effects_finish(s);
    ui_input_finish(s);
    ui_finish(s);
    activation_finish(s);
    xdg_shell_finish(s);
    if (s->display) wl_display_destroy_clients(s->display);
    if (s->display) surfaces_finish(s);
    detach(&s->cursor_surface_destroy);
    if (s->scene) node_destroy(s->scene);
    cursor_glass_finish(s);
    cursor_finish(s);
    if (s->default_cursor) buffer_drop(s->default_cursor);
    cursor_theme_unwatch(s);
    libinput_finish(s);
    headless_finish(s);
    nested_finish(s);
    kms_destroy(s);
    power_finish(s);
    session_finish(s);
    keyboard_logical_finish(s);
    agent_unlease(s);
    agent_ai_reset(s);
    seat_destroy(s->ai_seat);
    seat_destroy(s->seat);
    settings_finish(&s->settings);
    if (s->render_timeline) timeline_unref(s->render_timeline);
    if (s->upload_source) wl_event_source_remove(s->upload_source);
    if (s->upload_trim) wl_event_source_remove(s->upload_trim);
    if (s->idle_trim) wl_event_source_remove(s->idle_trim);
    s->upload_source = s->upload_trim = s->idle_trim = NULL;
    if (s->renderer) render_destroy(s->renderer);
    if (s->grab_release) wl_event_source_remove(s->grab_release);
    if (s->grab_repeat_timer) wl_event_source_remove(s->grab_repeat_timer);
    s->grab_repeat_timer = NULL;
    buffers_finish();
    if (s->display) wl_display_destroy(s->display);
    tomoe_clear_bindings(s);
    free(s->grab_owner);
    free(s->grab_otherwise);
    free(s->event_ring);
    free(s->event_arena);
    free(s->hit_result);
    free(s->frames_result);
    free(s->animation_result);
    free(s->cursor_result);
    free(s->motion_result);
    free(s->output_preview);
    free(s->output_current);
    layers_preview_finish(s);
    presentation_finish(s);
    keyboard_profile_finish(s->keyboard_profile);
    free(s);
}
