#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

struct client;
struct seat_slot {
    struct client *client;
    const char *name;
    struct wl_seat *seat;
    struct wl_pointer *pointer;
    struct wl_keyboard *keyboard;
    char name_storage[64];
};
struct client {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct xdg_wm_base *wm_base;
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    struct wl_buffer *buffer;
    struct seat_slot seats[4];
    int seat_count;
    const char *role;
    int width;
    int height;
    bool configured;
    bool painted;
    struct zwlr_virtual_pointer_manager_v1 *pointer_manager;
    struct wl_seat *vp_seat;
    uint32_t pointer_x;
    uint32_t pointer_y;
    uint32_t pointer_extent_x;
    uint32_t pointer_extent_y;
    bool pointer_mode;
};

static void event(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    fputc('\n', stdout);
    fflush(stdout);
}

static const char *seat_label(struct seat_slot *slot) {
    return slot->name ? slot->name : "unknown";
}

static void pointer_enter(void *data, struct wl_pointer *pointer, uint32_t serial,
        struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy) {
    struct seat_slot *slot = data;
    event("event %s %s pointer enter %d %d", slot->client->role, seat_label(slot),
        (int)wl_fixed_to_double(sx), (int)wl_fixed_to_double(sy));
}

static void pointer_leave(void *data, struct wl_pointer *pointer, uint32_t serial,
        struct wl_surface *surface) {
    struct seat_slot *slot = data;
    event("event %s %s pointer leave", slot->client->role, seat_label(slot));
}

static void pointer_motion(void *data, struct wl_pointer *pointer, uint32_t time,
        wl_fixed_t sx, wl_fixed_t sy) {
    struct seat_slot *slot = data;
    event("event %s %s pointer motion %d %d", slot->client->role, seat_label(slot),
        (int)wl_fixed_to_double(sx), (int)wl_fixed_to_double(sy));
}

static void pointer_button(void *data, struct wl_pointer *pointer, uint32_t serial,
        uint32_t time, uint32_t button, uint32_t state) {
    struct seat_slot *slot = data;
    event("event %s %s pointer button %u %u", slot->client->role, seat_label(slot),
        button, state);
}

static void pointer_axis(void *data, struct wl_pointer *pointer, uint32_t time,
        uint32_t axis, wl_fixed_t value) {
    struct seat_slot *slot = data;
    event("event %s %s pointer axis %u %d", slot->client->role, seat_label(slot),
        axis, (int)wl_fixed_to_double(value));
}

static void pointer_frame(void *data, struct wl_pointer *pointer) {
}

static void pointer_axis_source(void *data, struct wl_pointer *pointer, uint32_t source) {
}

static void pointer_axis_stop(void *data, struct wl_pointer *pointer, uint32_t time,
        uint32_t axis) {
}

static void pointer_axis_discrete(void *data, struct wl_pointer *pointer, uint32_t axis,
        int32_t discrete) {
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter,
    .leave = pointer_leave,
    .motion = pointer_motion,
    .button = pointer_button,
    .axis = pointer_axis,
    .frame = pointer_frame,
    .axis_source = pointer_axis_source,
    .axis_stop = pointer_axis_stop,
    .axis_discrete = pointer_axis_discrete,
};

static void keyboard_keymap(void *data, struct wl_keyboard *keyboard, uint32_t format,
        int32_t fd, uint32_t size) {
    if (fd >= 0) close(fd);
}

static void keyboard_enter(void *data, struct wl_keyboard *keyboard, uint32_t serial,
        struct wl_surface *surface, struct wl_array *keys) {
    struct seat_slot *slot = data;
    event("event %s %s keyboard enter", slot->client->role, seat_label(slot));
}

static void keyboard_leave(void *data, struct wl_keyboard *keyboard, uint32_t serial,
        struct wl_surface *surface) {
    struct seat_slot *slot = data;
    event("event %s %s keyboard leave", slot->client->role, seat_label(slot));
}

static void keyboard_key(void *data, struct wl_keyboard *keyboard, uint32_t serial,
        uint32_t time, uint32_t key, uint32_t state) {
    struct seat_slot *slot = data;
    event("event %s %s keyboard key %u %u", slot->client->role, seat_label(slot), key, state);
}

static void keyboard_modifiers(void *data, struct wl_keyboard *keyboard, uint32_t serial,
        uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group) {
}

static void keyboard_repeat_info(void *data, struct wl_keyboard *keyboard, int32_t rate,
        int32_t delay) {
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keyboard_keymap,
    .enter = keyboard_enter,
    .leave = keyboard_leave,
    .key = keyboard_key,
    .modifiers = keyboard_modifiers,
    .repeat_info = keyboard_repeat_info,
};

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t capabilities) {
    struct seat_slot *slot = data;
    if ((capabilities & WL_SEAT_CAPABILITY_POINTER) && !slot->pointer) {
        slot->pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(slot->pointer, &pointer_listener, slot);
    }
    if ((capabilities & WL_SEAT_CAPABILITY_KEYBOARD) && !slot->keyboard) {
        slot->keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(slot->keyboard, &keyboard_listener, slot);
    }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name) {
    struct seat_slot *slot = data;
    snprintf(slot->name_storage, sizeof(slot->name_storage), "%s", name ? name : "");
    slot->name = slot->name_storage[0] ? slot->name_storage : "unknown";
    event("event %s %s seat name", slot->client->role, slot->name);
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_capabilities,
    .name = seat_name,
};

static void wm_ping(void *data, struct xdg_wm_base *base, uint32_t serial) {
    xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener wm_listener = {
    .ping = wm_ping,
};

static void toplevel_configure(void *data, struct xdg_toplevel *toplevel, int32_t width,
        int32_t height, struct wl_array *states) {
}

static void toplevel_close(void *data, struct xdg_toplevel *toplevel) {
}

static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure,
    .close = toplevel_close,
};

static void paint(struct client *client) {
    if (client->painted) return;
    client->painted = true;
    size_t stride = (size_t)client->width * 4;
    size_t size = stride * (size_t)client->height;
    int fd = memfd_create("dual-seat-buffer", MFD_CLOEXEC);
    if (fd < 0) {
        perror("memfd_create");
        exit(1);
    }
    if (ftruncate(fd, (off_t)size) < 0) {
        perror("ftruncate");
        exit(1);
    }
    uint32_t *pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (pixels == MAP_FAILED) {
        perror("mmap");
        exit(1);
    }
    uint32_t color = !strcmp(client->role, "A") ? 0xff224488u : 0xff884422u;
    for (size_t i = 0; i < size / 4; i++) pixels[i] = color;
    struct wl_shm_pool *pool = wl_shm_create_pool(client->shm, fd, (int32_t)size);
    client->buffer = wl_shm_pool_create_buffer(pool, 0, client->width, client->height,
        (int32_t)stride, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
}

static void xdg_surface_configure(void *data, struct xdg_surface *surface, uint32_t serial) {
    struct client *client = data;
    xdg_surface_ack_configure(surface, serial);
    client->configured = true;
    paint(client);
    if (client->buffer) {
        wl_surface_attach(client->surface, client->buffer, 0, 0);
        wl_surface_damage_buffer(client->surface, 0, 0, client->width, client->height);
        wl_surface_commit(client->surface);
    }
    event("ready %s", client->role);
}

static const struct xdg_surface_listener xdg_surface_listener = {
    .configure = xdg_surface_configure,
};

static void registry_global(void *data, struct wl_registry *registry, uint32_t name,
        const char *interface, uint32_t version) {
    struct client *client = data;
    if (!strcmp(interface, "wl_compositor")) {
        client->compositor = wl_registry_bind(registry, name, &wl_compositor_interface,
            version < 4 ? version : 4);
    } else if (!strcmp(interface, "wl_shm")) {
        client->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
    } else if (!strcmp(interface, "xdg_wm_base")) {
        client->wm_base = wl_registry_bind(registry, name, &xdg_wm_base_interface,
            version < 1 ? version : 1);
    } else if (!strcmp(interface, "wl_seat") && client->seat_count < 4) {
        struct seat_slot *slot = &client->seats[client->seat_count++];
        memset(slot, 0, sizeof(*slot));
        slot->client = client;
        slot->seat = wl_registry_bind(registry, name, &wl_seat_interface,
            version < 5 ? version : 5);
        wl_seat_add_listener(slot->seat, &seat_listener, slot);
        if (!client->vp_seat) client->vp_seat = slot->seat;
    } else if (!strcmp(interface, "zwlr_virtual_pointer_manager_v1") &&
            client->pointer_mode) {
        client->pointer_manager = wl_registry_bind(registry, name,
            &zwlr_virtual_pointer_manager_v1_interface, 2);
    }
}

static void registry_remove(void *data, struct wl_registry *registry, uint32_t name) {
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_remove,
};

static int run_pointer(struct client *client) {
    if (!client->pointer_manager || !client->vp_seat) {
        fprintf(stderr, "dual-seat-client: missing virtual pointer manager or seat\n");
        return 1;
    }
    struct zwlr_virtual_pointer_v1 *pointer =
        zwlr_virtual_pointer_manager_v1_create_virtual_pointer(client->pointer_manager,
            client->vp_seat);
    zwlr_virtual_pointer_v1_motion_absolute(pointer, 0, client->pointer_x, client->pointer_y,
        client->pointer_extent_x, client->pointer_extent_y);
    zwlr_virtual_pointer_v1_frame(pointer);
    wl_display_roundtrip(client->display);
    zwlr_virtual_pointer_v1_destroy(pointer);
    wl_display_roundtrip(client->display);
    return 0;
}

static int run_window(struct client *client, const char *role) {
    client->role = role;
    client->width = 320;
    client->height = 200;
    client->display = wl_display_connect(NULL);
    if (!client->display) {
        fprintf(stderr, "dual-seat-client: cannot connect\n");
        return 1;
    }
    client->registry = wl_display_get_registry(client->display);
    wl_registry_add_listener(client->registry, &registry_listener, client);
    wl_display_roundtrip(client->display);
    if (!client->compositor || !client->shm || !client->wm_base) {
        fprintf(stderr, "dual-seat-client: missing globals\n");
        return 1;
    }
    xdg_wm_base_add_listener(client->wm_base, &wm_listener, client);
    client->surface = wl_compositor_create_surface(client->compositor);
    client->xdg_surface = xdg_wm_base_get_xdg_surface(client->wm_base, client->surface);
    xdg_surface_add_listener(client->xdg_surface, &xdg_surface_listener, client);
    client->toplevel = xdg_surface_get_toplevel(client->xdg_surface);
    xdg_toplevel_add_listener(client->toplevel, &toplevel_listener, client);
    char app_id[64];
    snprintf(app_id, sizeof(app_id), "dual-%s", role);
    xdg_toplevel_set_app_id(client->toplevel, app_id);
    xdg_toplevel_set_title(client->toplevel, app_id);
    wl_surface_commit(client->surface);
    while (wl_display_dispatch(client->display) != -1) {}
    return 0;
}

int main(int argc, char **argv) {
    struct client client;
    memset(&client, 0, sizeof(client));
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc >= 2 && !strcmp(argv[1], "--pointer")) {
        if (argc != 6) {
            fprintf(stderr, "usage: %s --pointer X Y EXTENT_X EXTENT_Y\n", argv[0]);
            return 2;
        }
        client.pointer_mode = true;
        client.role = "P";
        client.pointer_x = (uint32_t)strtoul(argv[2], NULL, 10);
        client.pointer_y = (uint32_t)strtoul(argv[3], NULL, 10);
        client.pointer_extent_x = (uint32_t)strtoul(argv[4], NULL, 10);
        client.pointer_extent_y = (uint32_t)strtoul(argv[5], NULL, 10);
        client.display = wl_display_connect(NULL);
        if (!client.display) {
            fprintf(stderr, "dual-seat-client: cannot connect\n");
            return 1;
        }
        client.registry = wl_display_get_registry(client.display);
        wl_registry_add_listener(client.registry, &registry_listener, &client);
        wl_display_roundtrip(client.display);
        return run_pointer(&client);
    }
    if (argc != 2) {
        fprintf(stderr, "usage: %s ROLE\n", argv[0]);
        return 2;
    }
    return run_window(&client, argv[1]);
}
