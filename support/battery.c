#define _GNU_SOURCE

#include "battery.h"
#include "common.h"

#include <dirent.h>
#include <math.h>
#include <stdbool.h>

#define BATTERY_UPOWER "org.freedesktop.UPower"
#define BATTERY_PATH "/org/freedesktop/UPower/devices/DisplayDevice"
#define BATTERY_IFACE "org.freedesktop.UPower.Device"
#define BATTERY_DEFAULT_ROOT "/sys/class/power_supply"

#define BATTERY_MAX_TEXT 256U
#define BATTERY_MAX_DICT 64U
#define BATTERY_MAX_DIRS 256U
#define BATTERY_MAX_ROOT 4096U
#define BATTERY_MAX_PENDING 32U

enum { BATTERY_CALL_OWNER, BATTERY_CALL_GET_ALL };
enum { INV_PRESENT = 1U << 0, INV_PERCENTAGE = 1U << 1, INV_STATE = 1U << 2 };

struct battery_values {
    int present, present_value;
    int percentage;
    double percentage_value;
    int state;
    uint32_t state_value;
};

struct battery_call {
    struct sup_call link;
    int kind;
    struct tomoe_battery *battery;
    uint64_t owner_epoch, present_epoch, percentage_epoch, state_epoch, request_serial;
};

struct tomoe_battery {
    struct tomoe_bus *bus;
    tomoe_bus_slot *matches[2];
    struct sup_call *calls;
    size_t pending_count;
    char sysfs_root[BATTERY_MAX_ROOT + 1U];
    char sysfs_selected[BATTERY_MAX_ROOT + 1U];
    int sysfs_active;
    uint64_t sysfs_next_usec;
    int bus_disabled, upower_authoritative;
    char owner[256];
    uint64_t owner_epoch, present_epoch, percentage_epoch, state_epoch;
    uint64_t next_request_serial, applied_present_serial, applied_percentage_serial, applied_state_serial;
    int need_owner, need_get_all;
    struct battery_values raw, sysfs_raw;
    int available, charging, changed;
    uint8_t percent;
    uint64_t revision;
    char snapshot[64];
};

static void cancel_stale_calls(struct tomoe_battery *b);

static void public_default(struct tomoe_battery *b) {
    b->available = 0;
    b->percent = 100U;
    b->charging = 0;
}

static void refresh_public(struct tomoe_battery *b) {
    int old_avail = b->available, old_chg = b->charging;
    uint8_t old_pct = b->percent;
    const struct battery_values *v = b->upower_authoritative ? &b->raw : &b->sysfs_raw;
    if (!v->present) {
        public_default(b);
    } else {
        b->available = 1;
        double pct = v->percentage ? v->percentage_value : 100.0;
        if (!isfinite(pct)) pct = 100.0;
        if (pct < 0.0) pct = 0.0;
        if (pct > 100.0) pct = 100.0;
        b->percent = (uint8_t)(pct + 0.5);
        b->charging = v->state && v->state_value == 1U;
    }
    if (old_avail != b->available || old_pct != b->percent || old_chg != b->charging)
        sup_revision_bump(&b->revision, &b->changed);
}

const char *tomoe_battery_snapshot(struct tomoe_battery *b) {
    if (!b) return NULL;
    int n = snprintf(b->snapshot, sizeof(b->snapshot),
                     "(:available %s :percent %u :charging %s)",
                     b->available ? "t" : "nil", b->percent, b->charging ? "t" : "nil");
    return n < 0 || (size_t)n >= sizeof(b->snapshot) ? NULL : b->snapshot;
}

static uint8_t parse_capacity(const char *text) {
    const char *end = NULL, *start = sup_trim(text, &end);
    if (start == end || *start == '-') return 100U;
    char *after = NULL;
    errno = 0;
    unsigned long v = strtoul(start, &after, 10);
    if (errno || after != end || v > 255UL) return 100U;
    return v > 100UL ? 100U : (uint8_t)v;
}

static int name_cmp(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static int find_battery_path(struct tomoe_battery *b, char *path, size_t cap) {
    int root = open(b->sysfs_root, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NONBLOCK);
    if (root < 0) return 0;
    int scan_fd = dup(root);
    DIR *dir = scan_fd >= 0 ? fdopendir(scan_fd) : NULL;
    if (!dir) {
        if (scan_fd >= 0) close(scan_fd);
        close(root);
        return 0;
    }
    char *names[BATTERY_MAX_DIRS] = {0};
    size_t count = 0, visited = 0;
    for (struct dirent *e; (e = readdir(dir)); ) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (++visited > BATTERY_MAX_DIRS) break;
        if (!sup_bounded_string(e->d_name, 255U) || count >= BATTERY_MAX_DIRS) continue;
        if ((names[count] = strdup(e->d_name))) count++;
    }
    closedir(dir);
    qsort(names, count, sizeof(names[0]), name_cmp);
    int found = 0;
    for (size_t i = 0; i < count; i++) {
        int dev = openat(root, names[i], O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NONBLOCK);
        if (dev < 0) continue;
        struct stat st;
        char type[BATTERY_MAX_TEXT + 1U] = {0};
        int ok = fstat(dev, &st) == 0 && S_ISDIR(st.st_mode) &&
                 sup_read_attribute(dev, "type", type, sizeof(type)) >= 0 &&
                 sup_text_equals(type, "Battery");
        close(dev);
        if (!ok) continue;
        int n = snprintf(path, cap, "%s/%s", b->sysfs_root, names[i]);
        if (n >= 0 && (size_t)n < cap) found = 1;
        break;
    }
    for (size_t i = 0; i < count; i++) free(names[i]);
    close(root);
    return found;
}

static int read_sysfs_sample(struct tomoe_battery *b) {
    char path[BATTERY_MAX_ROOT + 1U] = {0};
    if (!find_battery_path(b, path, sizeof(path))) return 0;
    int dir = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NONBLOCK);
    if (dir < 0) return -EAGAIN;
    struct stat pinned, cur;
    char type[BATTERY_MAX_TEXT + 1U] = {0}, cap[BATTERY_MAX_TEXT + 1U] = {0}, st[BATTERY_MAX_TEXT + 1U] = {0};
    if (fstat(dir, &pinned) < 0 ||
        sup_read_attribute(dir, "type", type, sizeof(type)) < 0 ||
        !sup_text_equals(type, "Battery")) {
        close(dir);
        return -EAGAIN;
    }
    int cap_r = sup_read_attribute(dir, "capacity", cap, sizeof(cap));
    int st_r = sup_read_attribute(dir, "status", st, sizeof(st));
    int same = stat(path, &cur) == 0 && pinned.st_dev == cur.st_dev && pinned.st_ino == cur.st_ino;
    close(dir);
    if (!same) return -EAGAIN;
    memcpy(b->sysfs_selected, path, strlen(path) + 1U);
    b->sysfs_active = 1;
    b->sysfs_raw = (struct battery_values){
        .present = 1,
        .percentage = cap_r >= 0,
        .percentage_value = cap_r >= 0 ? parse_capacity(cap) : 100.0,
        .state = st_r >= 0,
        .state_value = st_r >= 0 && sup_text_equals(st, "Charging") ? 1U : 0U,
    };
    return 1;
}

static void read_sysfs(struct tomoe_battery *b) {
    int r = read_sysfs_sample(b);
    if (r == -EAGAIN) r = read_sysfs_sample(b);
    if (r <= 0) {
        b->sysfs_selected[0] = '\0';
        b->sysfs_active = 0;
        b->sysfs_next_usec = 0;
        memset(&b->sysfs_raw, 0, sizeof(b->sysfs_raw));
    }
    refresh_public(b);
}

static void start_sysfs(struct tomoe_battery *b) {
    b->upower_authoritative = 0;
    read_sysfs(b);
    if (b->sysfs_active)
        b->sysfs_next_usec = sup_deadline_after(sup_monotonic_usec(), SUP_SYSFS_INTERVAL_USEC);
}

static int battery_dict_cb(tomoe_bus_message *m, const char *key,
                           char vt, const char *vc, void *ctx) {
    (void)vc;
    struct battery_values *v = ctx;
    if (!strcmp(key, "IsPresent")) {
        if (vt != 'b') return -EBADMSG;
        int r = tomoe_message_read(m, "b", &v->present_value);
        if (r < 0) return r;
        v->present = 1;
        return 1;
    }
    if (!strcmp(key, "Percentage")) {
        if (vt != 'd') return -EBADMSG;
        int r = tomoe_message_read(m, "d", &v->percentage_value);
        if (r < 0 || !isfinite(v->percentage_value)) return -EBADMSG;
        v->percentage = 1;
        return 1;
    }
    if (!strcmp(key, "State")) {
        if (vt != 'u') return -EBADMSG;
        int r = tomoe_message_read(m, "u", &v->state_value);
        if (r < 0) return r;
        v->state = 1;
        return 1;
    }
    return 0;
}

static int read_property_dict(tomoe_bus_message *m, struct battery_values *v) {
    return sup_bus_walk_dict(m, BATTERY_MAX_DICT, BATTERY_MAX_TEXT, -EBADMSG, 0,
                             battery_dict_cb, v);
}

static void reset_upower_values(struct tomoe_battery *b) {
    memset(&b->raw, 0, sizeof(b->raw));
    memset(&b->sysfs_raw, 0, sizeof(b->sysfs_raw));
    b->upower_authoritative = 0;
    b->sysfs_active = 0;
    refresh_public(b);
}

static void clear_upower(struct tomoe_battery *b) {
    b->owner[0] = '\0';
    sup_bump_u64(&b->owner_epoch);
    cancel_stale_calls(b);
    memset(&b->raw, 0, sizeof(b->raw));
    memset(&b->sysfs_raw, 0, sizeof(b->sysfs_raw));
    b->need_owner = b->need_get_all = b->upower_authoritative = 0;
    refresh_public(b);
}

static void cancel_stale_calls(struct tomoe_battery *b) {
    struct sup_call **cur = &b->calls;
    while (*cur) {
        struct battery_call *c = (struct battery_call *)*cur;
        if (c->owner_epoch == b->owner_epoch) {
            cur = &(*cur)->next;
            continue;
        }
        *cur = c->link.next;
        if (b->pending_count) b->pending_count--;
        sup_bus_slot_clear(&c->link.slot);
        free(c);
    }
}

static int async_reply(tomoe_bus_message *m, void *userdata);

static int queue_owner(struct tomoe_battery *b) {
    for (const struct sup_call *p = b->calls; p; p = p->next)
        if (((const struct battery_call *)p)->kind == BATTERY_CALL_OWNER) return 0;
    struct battery_call *c = calloc(1, sizeof(*c));
    if (!c) return -ENOMEM;
    c->kind = BATTERY_CALL_OWNER;
    c->battery = b;
    c->owner_epoch = b->owner_epoch;
    int r = sup_bus_queue_call(b->bus, b->bus_disabled, &b->calls, &b->pending_count,
                               BATTERY_MAX_PENDING, &c->link, 1,
                               SUP_DBUS_NAME, SUP_DBUS_PATH, SUP_DBUS_NAME,
                               "GetNameOwner", async_reply, "s", BATTERY_UPOWER);
    if (r >= 0) b->need_owner = 0;
    return r;
}

static int queue_get_all(struct tomoe_battery *b) {
    struct battery_call *c = calloc(1, sizeof(*c));
    if (!c) return -ENOMEM;
    c->kind = BATTERY_CALL_GET_ALL;
    c->battery = b;
    c->owner_epoch = b->owner_epoch;
    c->present_epoch = b->present_epoch;
    c->percentage_epoch = b->percentage_epoch;
    c->state_epoch = b->state_epoch;
    c->request_serial = sup_bump_u64(&b->next_request_serial);
    int r = sup_bus_queue_call(b->bus, b->bus_disabled, &b->calls, &b->pending_count,
                               BATTERY_MAX_PENDING, &c->link, 1,
                               BATTERY_UPOWER, BATTERY_PATH, SUP_DBUS_PROPS,
                               "GetAll", async_reply, "s", BATTERY_IFACE);
    if (r >= 0) b->need_get_all = 0;
    return r;
}

static void adopt_owner(struct tomoe_battery *b, const char *owner, int reset) {
    if (reset) reset_upower_values(b);
    memcpy(b->owner, owner, strlen(owner) + 1U);
    sup_bump_u64(&b->owner_epoch);
    cancel_stale_calls(b);
}

static void fallback_to_sysfs(struct tomoe_battery *b) {
    clear_upower(b);
    start_sysfs(b);
}

static void handle_owner_reply(struct battery_call *c, tomoe_bus_message *m) {
    struct tomoe_battery *b = c->battery;
    if (c->owner_epoch != b->owner_epoch) return;
    if (m && tomoe_message_error(m)) {
        b->need_get_all = 1;
        (void)queue_get_all(b);
        return;
    }
    const char *owner = NULL;
    if (tomoe_message_read(m, "s", &owner) < 0 || !sup_valid_unique_name(owner)) return;
    if (b->owner[0] && strcmp(b->owner, owner)) return;
    b->need_owner = 0;
    adopt_owner(b, owner, !b->owner[0]);
    b->need_get_all = 1;
    (void)queue_get_all(b);
}

static void handle_get_all_reply(struct battery_call *c, tomoe_bus_message *m) {
    struct tomoe_battery *b = c->battery;
    if (c->owner_epoch != b->owner_epoch) return;
    if (sup_bus_reply_is_error(m)) {
        if (!b->upower_authoritative) start_sysfs(b);
        return;
    }
    const char *sender = tomoe_message_sender(m);
    if (!sender || !sup_valid_unique_name(sender)) return;
    if (b->owner[0] && strcmp(b->owner, sender)) return;
    if (!b->owner[0]) adopt_owner(b, sender, 1);
    struct battery_values v = {0};
    if (read_property_dict(m, &v) < 0) return;
    if (v.present && b->present_epoch == c->present_epoch &&
        c->request_serial >= b->applied_present_serial) {
        b->raw.present = v.present_value;
        b->applied_present_serial = c->request_serial;
    }
    if (v.percentage && b->percentage_epoch == c->percentage_epoch &&
        c->request_serial >= b->applied_percentage_serial) {
        b->raw.percentage = 1;
        b->raw.percentage_value = v.percentage_value;
        b->applied_percentage_serial = c->request_serial;
    }
    if (v.state && b->state_epoch == c->state_epoch &&
        c->request_serial >= b->applied_state_serial) {
        b->raw.state = 1;
        b->raw.state_value = v.state_value;
        b->applied_state_serial = c->request_serial;
    }
    b->upower_authoritative = 1;
    b->sysfs_active = 0;
    refresh_public(b);
    if (b->need_get_all) (void)queue_get_all(b);
}

static int owner_changed_signal(tomoe_bus_message *m, void *userdata) {
    struct tomoe_battery *b = userdata;
    const char *old_o = NULL, *new_o = NULL;
    if (!sup_bus_parse_owner_change(m, BATTERY_UPOWER, NULL, &old_o, &new_o)) return 1;
    if (b->owner[0] && old_o && *old_o && strcmp(b->owner, old_o)) return 1;
    if (new_o && *new_o) {
        adopt_owner(b, new_o, 1);
        b->need_owner = 0;
        b->need_get_all = 1;
        b->upower_authoritative = 0;
        (void)queue_get_all(b);
    } else {
        fallback_to_sysfs(b);
    }
    return 1;
}

static int properties_signal(tomoe_bus_message *m, void *userdata) {
    static const char *const inv_keys[] = { "IsPresent", "Percentage", "State" };
    struct tomoe_battery *b = userdata;
    const char *sender = tomoe_message_sender(m);
    if (!sup_bus_path_is(m, BATTERY_PATH) || !sender || !b->owner[0]) return 1;
    if (strcmp(sender, BATTERY_UPOWER) &&
        (!sup_valid_unique_name(sender) || strcmp(sender, b->owner)))
        return 1;
    const char *iface = NULL;
    if (tomoe_message_read(m, "s", &iface) < 0 || !iface || strcmp(iface, BATTERY_IFACE))
        return 1;
    struct battery_values v = {0};
    unsigned inv = 0;
    if (read_property_dict(m, &v) < 0 ||
        sup_bus_read_str_array(m, BATTERY_MAX_DICT, BATTERY_MAX_TEXT, 1, inv_keys, 3, &inv) < 0)
        return 1;
    if (!v.present && !v.percentage && !v.state && !inv) return 1;
    if (v.present || (inv & INV_PRESENT)) b->present_epoch++;
    if (v.percentage || (inv & INV_PERCENTAGE)) b->percentage_epoch++;
    if (v.state || (inv & INV_STATE)) b->state_epoch++;
    if (v.present) b->raw.present = v.present_value;
    if (v.percentage) { b->raw.percentage = 1; b->raw.percentage_value = v.percentage_value; }
    if (v.state) { b->raw.state = 1; b->raw.state_value = v.state_value; }
    if (inv) b->need_get_all = 1;
    if (v.present || v.percentage || v.state) {
        b->upower_authoritative = 1;
        b->sysfs_active = 0;
    }
    refresh_public(b);
    return 1;
}

static int async_reply(tomoe_bus_message *m, void *userdata) {
    struct battery_call *c = userdata;
    if (!c || !c->battery) return 1;
    struct tomoe_battery *b = c->battery;
    tomoe_bus_slot *slot = c->link.slot;
    c->link.slot = NULL;
    sup_call_remove(&b->calls, &b->pending_count, &c->link);
    if (c->kind == BATTERY_CALL_OWNER) handle_owner_reply(c, m);
    else handle_get_all_reply(c, m);
    sup_bus_slot_clear(&slot);
    free(c);
    return 1;
}

static void close_bus(struct tomoe_battery *b) {
    if (!b) return;
    sup_bus_slots_clear(b->matches, 2);
    sup_call_clear(&b->calls, &b->pending_count);
    sup_bus_close(&b->bus);
}

static void service_needs_cb(void *ctx) {
    struct tomoe_battery *b = ctx;
    if (b->need_owner && !b->owner[0]) (void)queue_owner(b);
    if (b->need_get_all) (void)queue_get_all(b);
}

static void disconnect_bus_cb(void *ctx, int err) {
    (void)err;
    struct tomoe_battery *b = ctx;
    b->bus_disabled = 1;
    close_bus(b);
    fallback_to_sysfs(b);
}

struct tomoe_battery *tomoe_battery_open(const char *sysfs_root, int *error) {
    if (!error) return NULL;
    *error = EINVAL;
    struct tomoe_battery *b = calloc(1, sizeof(*b));
    if (!b) { *error = ENOMEM; return NULL; }
    const char *root = sysfs_root && *sysfs_root ? sysfs_root : BATTERY_DEFAULT_ROOT;
    if (!sup_bounded_string(root, BATTERY_MAX_ROOT)) {
        free(b);
        *error = ENAMETOOLONG;
        return NULL;
    }
    memcpy(b->sysfs_root, root, strlen(root) + 1U);
    public_default(b);
    b->revision = 1;

    struct tomoe_bus *bus = NULL;
    if (tomoe_bus_open_system(&bus, SUP_SETUP_USEC) < 0) goto fallback;
    b->bus = bus;
    if (tomoe_bus_add_match(b->bus, &b->matches[0],
            "type='signal',sender='org.freedesktop.DBus',path='/org/freedesktop/DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='org.freedesktop.UPower'",
            owner_changed_signal, b) < 0 ||
        tomoe_bus_add_match(b->bus, &b->matches[1],
            "type='signal',sender='org.freedesktop.UPower',path='/org/freedesktop/UPower/devices/DisplayDevice',interface='org.freedesktop.DBus.Properties',member='PropertiesChanged'",
            properties_signal, b) < 0 ||
        queue_owner(b) < 0 ||
        tomoe_bus_set_timeout(b->bus, SUP_REQUEST_USEC) < 0) {
        close_bus(b);
        goto fallback;
    }
    *error = 0;
    return b;

fallback:
    b->bus_disabled = 1;
    start_sysfs(b);
    *error = 0;
    return b;
}

int tomoe_battery_poll(struct tomoe_battery *b) {
    if (!b) return -EINVAL;
    b->changed = 0;
    service_needs_cb(b);
    sup_bus_poll_drain(&b->bus, service_needs_cb, disconnect_bus_cb, NULL, b);
    if (b->sysfs_active) {
        uint64_t now = sup_monotonic_usec();
        if (now >= b->sysfs_next_usec) {
            read_sysfs(b);
            if (b->sysfs_active)
                b->sysfs_next_usec = sup_deadline_after(now, SUP_SYSFS_INTERVAL_USEC);
        }
    }
    service_needs_cb(b);
    return b->changed ? 1 : 0;
}

int tomoe_battery_fd(const struct tomoe_battery *b) { return b ? sup_bus_fd(b->bus) : -1; }
unsigned tomoe_battery_mask(const struct tomoe_battery *b) { return b ? sup_bus_mask(b->bus) : 1U; }

int tomoe_battery_timeout(const struct tomoe_battery *b, int max_ms) {
    if (!b) return max_ms;
    uint64_t best = sup_call_min_deadline(b->calls, UINT64_MAX);
    if (b->sysfs_active && b->sysfs_next_usec < best) best = b->sysfs_next_usec;
    return sup_timeout_ms(best, max_ms);
}

void tomoe_battery_close(struct tomoe_battery *b) {
    if (!b) return;
    close_bus(b);
    free(b);
}
