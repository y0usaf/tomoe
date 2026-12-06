#define _GNU_SOURCE

#include "notifications.h"
#include "common.h"

#include <stdbool.h>

#define NOTIFICATION_NAME "org.freedesktop.Notifications"
#define NOTIFICATION_PATH "/org/freedesktop/Notifications"
#define NOTIFICATION_INTERFACE "org.freedesktop.Notifications"

#define NOTIFICATION_MAX_RECORDS 64U
#define NOTIFICATION_MAX_TEXT 4096U
#define NOTIFICATION_MAX_ACTIONS 64U
#define NOTIFICATION_MAX_HINTS 64U
#define NOTIFICATION_MAX_TEXT_BYTES (256U * 1024U)
#define NOTIFICATION_DEFAULT_TIMEOUT_USEC 5000000ULL

struct notification_record {
    uint32_t id;
    int urgent;
    uint64_t generation, deadline_usec;
    char app[NOTIFICATION_MAX_TEXT + 1U];
    char summary[NOTIFICATION_MAX_TEXT + 1U];
    char body[NOTIFICATION_MAX_TEXT + 1U];
};

struct tomoe_notifications {
    struct tomoe_bus *bus;
    tomoe_bus_slot *object_slot;
    struct notification_record *records[NOTIFICATION_MAX_RECORDS];
    size_t count;
    uint32_t next_id;
    uint64_t revision;
    char *snapshot;
    int available, failed, failure, changed;
};

static void close_bus(struct tomoe_notifications *n) {
    if (!n) return;
    sup_bus_slot_clear(&n->object_slot);
    sup_bus_close(&n->bus);
}

static void mark_bus_failed(struct tomoe_notifications *n, int result) {
    if (n->failed) return;
    n->failed = 1;
    n->failure = sup_positive_error(result);
    n->available = 0;
    for (size_t i = 0; i < n->count; i++) {
        free(n->records[i]);
        n->records[i] = NULL;
    }
    n->count = 0;
    sup_revision_bump(&n->revision, &n->changed);
}

static int reply_err(struct tomoe_notifications *n, tomoe_bus_message *m,
                     const char *suffix, const char *what) {
    char name[64];
    snprintf(name, sizeof(name), "org.freedesktop.Notifications.Error.%s", suffix);
    int r = tomoe_reply_method_error(m, name, "%s", what);
    if (r < 0) { mark_bus_failed(n, r); return r; }
    return 1;
}

static int reply_check(struct tomoe_notifications *n, int r) {
    if (r < 0) { mark_bus_failed(n, r); return r; }
    return 1;
}

const char *tomoe_notifications_snapshot(struct tomoe_notifications *n) {
    if (!n) return NULL;
    struct sup_buf b = {0};
    int r = sup_buf_fmt(&b, "(:available %s :items (", n->available ? "t" : "nil");
    for (size_t i = 0; r >= 0 && i < n->count; i++) {
        const struct notification_record *rec = n->records[i];
        if ((r = sup_buf_fmt(&b, "%s(:id %u :app ", i ? " " : "", rec->id)) < 0 ||
            (r = sup_buf_lisp_str(&b, rec->app)) < 0 ||
            (r = sup_buf_lit(&b, " :summary ")) < 0 ||
            (r = sup_buf_lisp_str(&b, rec->summary)) < 0 ||
            (r = sup_buf_lit(&b, " :body ")) < 0 ||
            (r = sup_buf_lisp_str(&b, rec->body)) < 0 ||
            (r = sup_buf_fmt(&b, " :urgent %s)", rec->urgent ? "t" : "nil")) < 0)
            break;
    }
    if (r >= 0) r = sup_buf_lit(&b, "))");
    return sup_snapshot_commit(&n->snapshot, &b, r);
}

static int find_record(const struct tomoe_notifications *n, uint32_t id) {
    for (size_t i = 0; i < n->count; i++)
        if (n->records[i]->id == id) return (int)i;
    return -1;
}

static size_t all_text_bytes(const struct tomoe_notifications *n, int skip) {
    size_t total = 0;
    for (size_t i = 0; i < n->count; i++) {
        if ((int)i == skip) continue;
        const struct notification_record *rec = n->records[i];
        total += strlen(rec->app) + strlen(rec->summary) + strlen(rec->body);
    }
    return total;
}

static int allocate_id(struct tomoe_notifications *n, uint32_t *out) {
    for (size_t tries = 0; tries <= NOTIFICATION_MAX_RECORDS; tries++) {
        uint32_t cand = ++n->next_id ? n->next_id : ++n->next_id;
        if (find_record(n, cand) < 0) { *out = cand; return 0; }
    }
    return -ENOSPC;
}

static void erase_record(struct tomoe_notifications *n, size_t idx) {
    free(n->records[idx]);
    for (size_t j = idx + 1U; j < n->count; j++) n->records[j - 1U] = n->records[j];
    n->records[--n->count] = NULL;
}

static void expire_due(struct tomoe_notifications *n, uint64_t now) {
    for (size_t i = 0; i < n->count; ) {
        if (n->records[i]->deadline_usec && n->records[i]->deadline_usec <= now) {
            uint32_t id = n->records[i]->id;
            erase_record(n, i);
            sup_revision_bump(&n->revision, &n->changed);
            if (n->bus && !n->failed) {
                int r = tomoe_bus_emit_signal(n->bus, NOTIFICATION_PATH, NOTIFICATION_INTERFACE,
                                              "NotificationClosed", "uu", id, 1U);
                if (r < 0) { mark_bus_failed(n, r); return; }
            }
        } else i++;
    }
}

static int hint_cb(tomoe_bus_message *m, const char *key,
                   char vt, const char *vc, void *ctx) {
    (void)vc;
    if (!strcmp(key, "urgency") && vt == 'y') {
        uint8_t val = 0;
        int r = tomoe_message_read(m, "y", &val);
        if (r < 0) return r;
        *(int *)ctx = val >= 2U;
        return 1;
    }
    return 0;
}

static int method_get_server_information(tomoe_bus_message *m, void *userdata) {
    return reply_check(userdata,
        tomoe_reply_method_return(m, "ssss", "tomoe", "tomoe", TOMOE_VERSION, "1.2"));
}

static int method_get_capabilities(tomoe_bus_message *m, void *userdata) {
    return reply_check(userdata, tomoe_reply_method_return(m, "as", 1, "body"));
}

static int method_notify(tomoe_bus_message *m, void *userdata) {
    struct tomoe_notifications *n = userdata;
    const char *app = NULL, *icon = NULL, *summary = NULL, *body = NULL;
    uint32_t replaces = 0;
    int32_t timeout_ms = -1;
    int urgent = 0;

    if (tomoe_message_read(m, "susss", &app, &replaces, &icon, &summary, &body) < 0 ||
        !sup_bounded_string(app, NOTIFICATION_MAX_TEXT) ||
        !sup_bounded_string(summary, NOTIFICATION_MAX_TEXT) ||
        !sup_bounded_string(body, NOTIFICATION_MAX_TEXT) ||
        !sup_bounded_string(icon, NOTIFICATION_MAX_TEXT))
        return reply_err(n, m, "InvalidArgs", "invalid notification text or arguments");
    if (sup_bus_read_str_array(m, NOTIFICATION_MAX_ACTIONS, NOTIFICATION_MAX_TEXT, 0, NULL, 0, NULL) < 0)
        return reply_err(n, m, "InvalidArgs", "too many or invalid notification actions");
    if (sup_bus_walk_dict(m, NOTIFICATION_MAX_HINTS, NOTIFICATION_MAX_TEXT, -E2BIG, 1, hint_cb, &urgent) < 0)
        return reply_err(n, m, "InvalidArgs", "too many or invalid notification hints");
    if (tomoe_message_read(m, "i", &timeout_ms) < 0 || tomoe_message_at_end(m, 1) <= 0)
        return reply_err(n, m, "InvalidArgs", "malformed notification arguments");

    int existing = replaces ? find_record(n, replaces) : -1;
    if (existing < 0 && n->count >= NOTIFICATION_MAX_RECORDS)
        return reply_err(n, m, "Failed", "notification limit reached");

    size_t cand_bytes = strlen(app) + strlen(summary) + strlen(body);
    if (cand_bytes > NOTIFICATION_MAX_TEXT_BYTES ||
        all_text_bytes(n, existing) > NOTIFICATION_MAX_TEXT_BYTES - cand_bytes)
        return reply_err(n, m, "Failed", "notification text limit reached");

    struct notification_record *rec = calloc(1, sizeof(*rec));
    if (!rec) return reply_err(n, m, "Failed", "out of memory");
    if (replaces) rec->id = replaces;
    else if (allocate_id(n, &rec->id)) {
        free(rec);
        return reply_err(n, m, "Failed", "notification IDs exhausted");
    }
    rec->urgent = urgent;
    rec->generation = existing >= 0 ? n->records[existing]->generation + 1U : 1U;
    if (!rec->generation) rec->generation = 1;
    memcpy(rec->app, app, strlen(app) + 1U);
    memcpy(rec->summary, summary, strlen(summary) + 1U);
    memcpy(rec->body, body, strlen(body) + 1U);
    uint64_t now = sup_monotonic_usec();
    if (timeout_ms < 0)
        rec->deadline_usec = sup_deadline_after(now, NOTIFICATION_DEFAULT_TIMEOUT_USEC);
    else if (timeout_ms > 0)
        rec->deadline_usec = sup_deadline_after(now, (uint64_t)(uint32_t)timeout_ms * 1000ULL);

    if (existing >= 0) erase_record(n, (size_t)existing);
    n->records[n->count++] = rec;
    sup_revision_bump(&n->revision, &n->changed);
    return reply_check(n, tomoe_reply_method_return(m, "u", rec->id));
}

static int method_close_notification(tomoe_bus_message *m, void *userdata) {
    struct tomoe_notifications *n = userdata;
    uint32_t id = 0;
    if (tomoe_message_read(m, "u", &id) < 0 || tomoe_message_at_end(m, 1) <= 0)
        return reply_err(n, m, "InvalidArgs", "malformed CloseNotification arguments");
    int idx = find_record(n, id);
    if (idx >= 0) {
        erase_record(n, (size_t)idx);
        sup_revision_bump(&n->revision, &n->changed);
        if (n->bus && !n->failed) {
            int r = tomoe_bus_emit_signal(n->bus, NOTIFICATION_PATH, NOTIFICATION_INTERFACE,
                                          "NotificationClosed", "uu", id, 3U);
            if (r < 0) mark_bus_failed(n, r);
        }
    }
    return reply_check(n, tomoe_reply_method_return(m, ""));
}

static const struct tomoe_bus_method notification_methods[] = {
    { "GetServerInformation", "", "ssss", method_get_server_information },
    { "GetCapabilities", "", "as", method_get_capabilities },
    { "Notify", "susssasa{sv}i", "u", method_notify },
    { "CloseNotification", "u", "", method_close_notification },
};

static const struct tomoe_bus_signal notification_signals[] = {
    { "NotificationClosed", "uu" },
};

struct tomoe_notifications *tomoe_notifications_open(int *error) {
    if (!error) return NULL;
    *error = EINVAL;
    struct tomoe_notifications *n = calloc(1, sizeof(*n));
    if (!n) { *error = ENOMEM; return NULL; }
    struct tomoe_bus *bus = NULL;
    int r = tomoe_bus_open_session(&bus, SUP_SETUP_USEC);
    if (r < 0) goto failed;
    r = tomoe_bus_request_name(bus, NOTIFICATION_NAME);
    if (r <= 0) { if (!r) r = -EEXIST; goto failed; }
    r = tomoe_bus_add_object(bus, &n->object_slot, NOTIFICATION_PATH, NOTIFICATION_INTERFACE,
                             notification_methods, 4, NULL, 0, notification_signals, 1, n);
    if (r < 0) goto failed;
    n->bus = bus;
    n->available = 1;
    n->revision = 1;
    *error = 0;
    return n;

failed:
    sup_bus_slot_clear(&n->object_slot);
    tomoe_bus_unref(bus);
    free(n);
    *error = sup_positive_error(r);
    return NULL;
}

static void notif_step(void *ctx) { expire_due(ctx, sup_monotonic_usec()); }
static void notif_err(void *ctx, int err) { mark_bus_failed(ctx, err); }
static int notif_stopped(void *ctx) { return ((struct tomoe_notifications *)ctx)->failed; }

int tomoe_notifications_poll(struct tomoe_notifications *n) {
    if (!n) return -EINVAL;
    if (n->failed) { close_bus(n); return -n->failure; }
    n->changed = 0;
    expire_due(n, sup_monotonic_usec());
    sup_bus_poll_drain(&n->bus, notif_step, notif_err, notif_stopped, n);
    expire_due(n, sup_monotonic_usec());
    if (n->failed) { int f = n->failure; close_bus(n); return -f; }
    return n->changed ? 1 : 0;
}

int tomoe_notifications_fd(const struct tomoe_notifications *n) { return n ? sup_bus_fd(n->bus) : -1; }
unsigned tomoe_notifications_mask(const struct tomoe_notifications *n) { return n ? sup_bus_mask(n->bus) : 1U; }

int tomoe_notifications_timeout(const struct tomoe_notifications *n, int max_ms) {
    if (!n) return max_ms;
    uint64_t best = UINT64_MAX;
    for (size_t i = 0; i < n->count; i++) {
        uint64_t d = n->records[i]->deadline_usec;
        if (d && d < best) best = d;
    }
    return sup_timeout_ms(best, max_ms);
}

void tomoe_notifications_close(struct tomoe_notifications *n) {
    if (!n) return;
    close_bus(n);
    for (size_t i = 0; i < n->count; i++) free(n->records[i]);
    free(n->snapshot);
    free(n);
}
