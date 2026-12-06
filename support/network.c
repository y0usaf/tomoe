#define _GNU_SOURCE

#include "network.h"
#include "common.h"

#include <dirent.h>
#include <math.h>

#define NETWORK_NM "org.freedesktop.NetworkManager"
#define NETWORK_ROOT_PATH "/org/freedesktop/NetworkManager"
#define NETWORK_ROOT_IFACE "org.freedesktop.NetworkManager"
#define NETWORK_CONN_IFACE "org.freedesktop.NetworkManager.Connection.Active"
#define NETWORK_AP_IFACE "org.freedesktop.NetworkManager.AccessPoint"
#define NETWORK_NO_PATH "/"
#define NETWORK_WIFI_TYPE "802-11-wireless"
#define NETWORK_STATE_CONNECTED 50U
#define NETWORK_DEFAULT_ROOT "/sys/class/net"

#define NETWORK_MAX_TEXT 4096U
#define NETWORK_MAX_PATH 4096U
#define NETWORK_MAX_SSID 4096U
#define NETWORK_MAX_DICT 32U
#define NETWORK_MAX_DIRS 256U
#define NETWORK_MAX_PENDING 64U

enum { NETWORK_CALL_OWNER, NETWORK_CALL_GET_ALL };
enum network_scope { NETWORK_SCOPE_ROOT, NETWORK_SCOPE_CONN, NETWORK_SCOPE_AP };
enum {
    INV_STATE = 1U << 0, INV_PRIMARY = 1U << 1, INV_TYPE = 1U << 2,
    INV_SPECIFIC = 1U << 3, INV_SSID = 1U << 4, INV_STRENGTH = 1U << 5,
};

struct network_props {
    int state, primary, type, specific, ssid, strength;
    uint32_t state_value;
    char primary_value[NETWORK_MAX_PATH + 1U];
    char type_value[NETWORK_MAX_TEXT + 1U];
    char specific_value[NETWORK_MAX_PATH + 1U];
    unsigned char ssid_value[NETWORK_MAX_SSID];
    size_t ssid_length;
    uint8_t strength_value;
};

struct network_call {
    struct sup_call link;
    int kind;
    enum network_scope scope;
    struct tomoe_network *network;
    uint64_t owner_epoch, primary_chain_epoch, primary_signal_epoch;
    uint64_t specific_chain_epoch, specific_signal_epoch;
    uint64_t state_epoch, type_epoch, ssid_epoch, strength_epoch, request_serial;
    char path[NETWORK_MAX_PATH + 1U];
    char owner[256];
};

struct network_raw {
    int state_known, primary_known, type_known, specific_known, ssid_known, strength_known;
    uint32_t state;
    char primary[NETWORK_MAX_PATH + 1U];
    char type[NETWORK_MAX_TEXT + 1U];
    char specific[NETWORK_MAX_PATH + 1U];
    unsigned char ssid[NETWORK_MAX_SSID];
    size_t ssid_length;
    uint8_t strength;
};

struct tomoe_network {
    struct tomoe_bus *bus;
    tomoe_bus_slot *matches[3];
    struct sup_call *calls;
    size_t pending_count;

    char sysfs_root[NETWORK_MAX_PATH + 1U];
    int sysfs_enabled, sysfs_connected;
    uint64_t sysfs_next_usec;

    int bus_disabled, nm_authoritative;
    char owner[256];
    uint64_t owner_epoch, state_epoch, primary_chain_epoch, primary_signal_epoch;
    uint64_t type_epoch, specific_chain_epoch, specific_signal_epoch, ssid_epoch, strength_epoch;
    uint64_t next_request_serial, applied_state_serial, applied_primary_serial;
    uint64_t applied_type_serial, applied_specific_serial, applied_ssid_serial, applied_strength_serial;
    int need_owner, need_root, need_conn, need_ap;

    struct network_raw raw;
    int connected, ssid_present, changed;
    uint32_t public_ssid[NETWORK_MAX_SSID];
    size_t public_ssid_length;
    uint8_t strength;
    uint64_t revision;
    char *snapshot;
};

static void cancel_stale_calls(struct tomoe_network *n);

static int path_is_none(const char *p) { return !p[0] || !strcmp(p, NETWORK_NO_PATH); }

static int decode_ssid(const unsigned char *data, size_t len, uint32_t *out, size_t *out_len) {
    size_t i = 0, count = 0;
    while (i < len) {
        uint32_t cp = 0xfffdU;
        size_t step = 1U;
        unsigned char b0 = data[i];
        if (b0 < 0x80U) {
            cp = b0;
        } else if (b0 >= 0xc2U && b0 <= 0xdfU) {
            if (i + 1U >= len) step = len - i;
            else if ((data[i + 1U] & 0xc0U) == 0x80U) {
                cp = (((uint32_t)b0 & 0x1fU) << 6U) | (data[i + 1U] & 0x3fU);
                step = 2U;
            }
        } else if (b0 >= 0xe0U && b0 <= 0xefU && i + 1U < len) {
            unsigned char b1 = data[i + 1U];
            if ((b1 & 0xc0U) == 0x80U && (b0 != 0xe0U || b1 >= 0xa0U) && (b0 != 0xedU || b1 <= 0x9fU)) {
                if (i + 2U >= len) step = len - i;
                else if ((data[i + 2U] & 0xc0U) == 0x80U) {
                    cp = (((uint32_t)b0 & 0x0fU) << 12U) | (((uint32_t)b1 & 0x3fU) << 6U) | (data[i + 2U] & 0x3fU);
                    step = 3U;
                } else step = 2U;
            }
        } else if (b0 >= 0xf0U && b0 <= 0xf4U && i + 1U < len) {
            unsigned char b1 = data[i + 1U];
            if ((b1 & 0xc0U) == 0x80U && (b0 != 0xf0U || b1 >= 0x90U) && (b0 != 0xf4U || b1 <= 0x8fU)) {
                if (i + 2U >= len) step = len - i;
                else if ((data[i + 2U] & 0xc0U) == 0x80U) {
                    if (i + 3U >= len) step = len - i;
                    else if ((data[i + 3U] & 0xc0U) == 0x80U) {
                        cp = (((uint32_t)b0 & 0x07U) << 18U) | (((uint32_t)b1 & 0x3fU) << 12U) |
                             (((uint32_t)data[i + 2U] & 0x3fU) << 6U) | (data[i + 3U] & 0x3fU);
                        step = 4U;
                    } else step = 3U;
                } else step = 2U;
            }
        }
        if (count >= NETWORK_MAX_SSID) return -E2BIG;
        out[count++] = cp;
        i += step;
    }
    *out_len = count;
    return 0;
}

static void public_from_source(struct tomoe_network *n) {
    int connected = 0, ssid_present = 0;
    uint8_t strength = 0;
    uint32_t decoded[NETWORK_MAX_SSID];
    size_t ssid_len = 0;

    if (n->nm_authoritative) {
        connected = n->raw.state_known && n->raw.state >= NETWORK_STATE_CONNECTED;
        if (connected && n->raw.primary_known && !path_is_none(n->raw.primary) &&
            n->raw.type_known && !strcmp(n->raw.type, NETWORK_WIFI_TYPE) &&
            n->raw.specific_known && !path_is_none(n->raw.specific)) {
            if (n->raw.ssid_known && decode_ssid(n->raw.ssid, n->raw.ssid_length, decoded, &ssid_len) == 0)
                ssid_present = 1;
            if (n->raw.strength_known)
                strength = n->raw.strength > 100U ? 100U : n->raw.strength;
        }
    } else if (n->sysfs_enabled) {
        connected = n->sysfs_connected;
    }

    int ssid_changed = n->ssid_present != ssid_present || n->public_ssid_length != ssid_len ||
                       (ssid_len && memcmp(n->public_ssid, decoded, ssid_len * sizeof(*decoded)));
    if (n->connected != connected || ssid_changed || n->strength != strength) {
        n->connected = connected;
        n->ssid_present = ssid_present;
        n->strength = strength;
        n->public_ssid_length = ssid_len;
        if (ssid_len) memcpy(n->public_ssid, decoded, ssid_len * sizeof(*decoded));
        sup_revision_bump(&n->revision, &n->changed);
    }
}

const char *tomoe_network_snapshot(struct tomoe_network *n) {
    if (!n) return NULL;
    struct sup_buf b = {0};
    int r = sup_buf_fmt(&b, "(:connected %s :ssid ", n->connected ? "t" : "nil");
    if (r >= 0) {
        if (!n->ssid_present) {
            r = sup_buf_lit(&b, "nil");
        } else {
            r = sup_buf_lit(&b, "(");
            for (size_t i = 0; r >= 0 && i < n->public_ssid_length; i++)
                r = sup_buf_fmt(&b, "%s%u", i ? " " : "", n->public_ssid[i]);
            if (r >= 0) r = sup_buf_lit(&b, ")");
        }
    }
    if (r >= 0) r = sup_buf_fmt(&b, " :strength %u)", n->strength);
    return sup_snapshot_commit(&n->snapshot, &b, r);
}

static int sysfs_scan(struct tomoe_network *n, int *connected) {
    int root = open(n->sysfs_root, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NONBLOCK);
    if (root < 0) return -errno;
    int scan_fd = dup(root);
    DIR *dir = scan_fd >= 0 ? fdopendir(scan_fd) : NULL;
    if (!dir) {
        if (scan_fd >= 0) close(scan_fd);
        close(root);
        return -errno;
    }
    size_t visited = 0;
    int found = 0;
    for (struct dirent *e; (e = readdir(dir)); ) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (++visited > NETWORK_MAX_DIRS) break;
        if (!strcmp(e->d_name, "lo") || !sup_bounded_string(e->d_name, NETWORK_MAX_TEXT)) continue;
        int dev = openat(root, e->d_name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NONBLOCK);
        if (dev < 0) continue;
        struct stat st, cur;
        char oper[NETWORK_MAX_TEXT + 1U] = {0};
        int ok = fstat(dev, &st) == 0 && S_ISDIR(st.st_mode) &&
                 sup_read_attribute(dev, "operstate", oper, sizeof(oper)) >= 0 &&
                 fstatat(root, e->d_name, &cur, 0) == 0 &&
                 cur.st_dev == st.st_dev && cur.st_ino == st.st_ino;
        if (ok && sup_text_equals(oper, "up")) found = 1;
        close(dev);
        if (found) break;
    }
    closedir(dir);
    close(root);
    *connected = found;
    return 0;
}

static int read_sysfs(struct tomoe_network *n) {
    int conn = 0;
    int r = sysfs_scan(n, &conn);
    n->sysfs_connected = r < 0 ? 0 : conn;
    if (!n->nm_authoritative) public_from_source(n);
    return r;
}

static void start_sysfs(struct tomoe_network *n) {
    n->nm_authoritative = 0;
    n->sysfs_enabled = 1;
    if (read_sysfs(n) >= 0) {
        n->sysfs_next_usec = sup_deadline_after(sup_monotonic_usec(), SUP_SYSFS_INTERVAL_USEC);
    } else {
        n->sysfs_enabled = 0;
        n->sysfs_connected = 0;
        public_from_source(n);
    }
}

static void clear_ap(struct tomoe_network *n) {
    n->raw.ssid_known = n->raw.strength_known = 0;
    n->raw.ssid_length = 0;
    n->raw.strength = 0;
    n->ssid_epoch++;
    n->strength_epoch++;
}

static void clear_conn(struct tomoe_network *n) {
    n->raw.type_known = n->raw.specific_known = 0;
    n->raw.type[0] = n->raw.specific[0] = '\0';
    n->type_epoch++;
    n->specific_signal_epoch++;
    n->specific_chain_epoch++;
    clear_ap(n);
}

static void clear_primary(struct tomoe_network *n) {
    n->raw.primary_known = 0;
    n->raw.primary[0] = '\0';
    n->primary_chain_epoch++;
    n->primary_signal_epoch++;
    clear_conn(n);
}

static void reset_nm_values(struct tomoe_network *n) {
    n->raw.state_known = 0;
    n->raw.state = 0;
    n->state_epoch++;
    clear_primary(n);
}

static void fallback_to_sysfs(struct tomoe_network *n) {
    n->owner[0] = '\0';
    sup_bump_u64(&n->owner_epoch);
    cancel_stale_calls(n);
    reset_nm_values(n);
    n->nm_authoritative = 0;
    public_from_source(n);
    start_sysfs(n);
}

static int network_dict_cb(tomoe_bus_message *m, const char *key,
                           char vt, const char *vc, void *ctx) {
    struct network_props *p = ctx;
    const char *s = NULL;
    int r;
    if (!strcmp(key, "State")) {
        if (vt != 'u') return -EBADMSG;
        if ((r = tomoe_message_read(m, "u", &p->state_value)) < 0) return r;
        p->state = 1;
        return 1;
    }
    if (!strcmp(key, "PrimaryConnection")) {
        if (vt != 'o') return -EBADMSG;
        if ((r = tomoe_message_read(m, "o", &s)) < 0) return r;
        if (!sup_valid_object_path(s, NETWORK_MAX_PATH)) return -EBADMSG;
        if ((r = sup_copy_bounded(p->primary_value, sizeof(p->primary_value), s, NETWORK_MAX_PATH)) < 0) return r;
        p->primary = 1;
        return 1;
    }
    if (!strcmp(key, "Type")) {
        if (vt != 's') return -EBADMSG;
        if ((r = tomoe_message_read(m, "s", &s)) < 0) return r;
        if ((r = sup_copy_bounded(p->type_value, sizeof(p->type_value), s, NETWORK_MAX_TEXT)) < 0) return r;
        p->type = 1;
        return 1;
    }
    if (!strcmp(key, "SpecificObject")) {
        if (vt != 'o') return -EBADMSG;
        if ((r = tomoe_message_read(m, "o", &s)) < 0) return r;
        if (!sup_valid_object_path(s, NETWORK_MAX_PATH)) return -EBADMSG;
        if ((r = sup_copy_bounded(p->specific_value, sizeof(p->specific_value), s, NETWORK_MAX_PATH)) < 0) return r;
        p->specific = 1;
        return 1;
    }
    if (!strcmp(key, "Ssid")) {
        if (vt != 'a' || !vc || strcmp(vc, "y")) return -EBADMSG;
        const void *data = NULL;
        size_t len = 0;
        if ((r = tomoe_message_read_array(m, 'y', &data, &len)) < 0) return r;
        if (len > NETWORK_MAX_SSID) return -E2BIG;
        if (len) memcpy(p->ssid_value, data, len);
        p->ssid_length = len;
        p->ssid = 1;
        return 1;
    }
    if (!strcmp(key, "Strength")) {
        if (vt != 'y') return -EBADMSG;
        if ((r = tomoe_message_read(m, "y", &p->strength_value)) < 0) return r;
        p->strength = 1;
        return 1;
    }
    return 0;
}

static int read_property_dict(tomoe_bus_message *m, struct network_props *p) {
    return sup_bus_walk_dict(m, NETWORK_MAX_DICT, NETWORK_MAX_TEXT, -EBADMSG, 0,
                             network_dict_cb, p);
}

static int sender_matches(const struct tomoe_network *n, tomoe_bus_message *m) {
    const char *s = tomoe_message_sender(m);
    return s && sup_valid_unique_name(s) && n->owner[0] && !strcmp(s, n->owner);
}

static void mark_nm_observed(struct tomoe_network *n) {
    n->nm_authoritative = 1;
    n->sysfs_enabled = 0;
    public_from_source(n);
}

static int ok_apply(const struct network_call *c, uint64_t ce, uint64_t ne, uint64_t applied) {
    return !c || (ce == ne && c->request_serial >= applied);
}

static void apply_values(struct tomoe_network *n, enum network_scope scope,
                         const struct network_props *p, unsigned inv,
                         const struct network_call *c) {
    int sig = !c, accepted = 0;
    if (scope == NETWORK_SCOPE_ROOT) {
        if (p->state && ok_apply(c, c ? c->state_epoch : 0, n->state_epoch, n->applied_state_serial)) {
            n->raw.state = p->state_value;
            n->raw.state_known = 1;
            if (sig) n->state_epoch++; else n->applied_state_serial = c->request_serial;
            accepted = 1;
        }
        if (p->primary && ok_apply(c, c ? c->primary_signal_epoch : 0, n->primary_signal_epoch, n->applied_primary_serial)) {
            int chg = !n->raw.primary_known || strcmp(n->raw.primary, p->primary_value);
            if (chg) { clear_conn(n); n->primary_chain_epoch++; }
            if (sig) n->primary_signal_epoch++; else n->applied_primary_serial = c->request_serial;
            memcpy(n->raw.primary, p->primary_value, strlen(p->primary_value) + 1U);
            n->raw.primary_known = 1;
            if (chg) { n->need_conn = !path_is_none(p->primary_value); cancel_stale_calls(n); }
            else if (!n->raw.type_known || !n->raw.specific_known) n->need_conn = !path_is_none(p->primary_value);
            accepted = 1;
        }
        if (inv & INV_STATE) { n->raw.state_known = 0; n->state_epoch++; n->need_root = 1; }
        if (inv & INV_PRIMARY) { clear_primary(n); n->need_root = 1; cancel_stale_calls(n); }
    } else if (scope == NETWORK_SCOPE_CONN) {
        if (p->type && ok_apply(c, c ? c->type_epoch : 0, n->type_epoch, n->applied_type_serial)) {
            memcpy(n->raw.type, p->type_value, strlen(p->type_value) + 1U);
            n->raw.type_known = 1;
            if (sig) n->type_epoch++; else n->applied_type_serial = c->request_serial;
            accepted = 1;
        }
        if (p->specific && ok_apply(c, c ? c->specific_signal_epoch : 0, n->specific_signal_epoch, n->applied_specific_serial)) {
            int chg = !n->raw.specific_known || strcmp(n->raw.specific, p->specific_value);
            if (chg) { clear_ap(n); n->specific_chain_epoch++; }
            if (sig) n->specific_signal_epoch++; else n->applied_specific_serial = c->request_serial;
            memcpy(n->raw.specific, p->specific_value, strlen(p->specific_value) + 1U);
            n->raw.specific_known = 1;
            if (chg) { n->need_ap = !path_is_none(p->specific_value); cancel_stale_calls(n); }
            else if (!n->raw.ssid_known || !n->raw.strength_known) n->need_ap = !path_is_none(p->specific_value);
            accepted = 1;
        }
        if (inv & INV_TYPE) { n->raw.type_known = 0; n->type_epoch++; n->need_conn = 1; }
        if (inv & INV_SPECIFIC) {
            n->raw.specific_known = 0; n->raw.specific[0] = '\0';
            n->specific_signal_epoch++; clear_ap(n);
            n->need_conn = 1; n->need_ap = 0; cancel_stale_calls(n);
        }
    } else {
        if (p->ssid && ok_apply(c, c ? c->ssid_epoch : 0, n->ssid_epoch, n->applied_ssid_serial)) {
            if (p->ssid_length) memcpy(n->raw.ssid, p->ssid_value, p->ssid_length);
            n->raw.ssid_length = p->ssid_length;
            n->raw.ssid_known = 1;
            if (sig) n->ssid_epoch++; else n->applied_ssid_serial = c->request_serial;
            accepted = 1;
        }
        if (p->strength && ok_apply(c, c ? c->strength_epoch : 0, n->strength_epoch, n->applied_strength_serial)) {
            n->raw.strength = p->strength_value;
            n->raw.strength_known = 1;
            if (sig) n->strength_epoch++; else n->applied_strength_serial = c->request_serial;
            accepted = 1;
        }
        if (inv & INV_SSID) { n->raw.ssid_known = 0; n->raw.ssid_length = 0; n->ssid_epoch++; n->need_ap = 1; }
        if (inv & INV_STRENGTH) { n->raw.strength_known = 0; n->raw.strength = 0; n->strength_epoch++; n->need_ap = 1; }
    }
    if (accepted) mark_nm_observed(n); else public_from_source(n);
}

static int call_is_current(const struct tomoe_network *n, const struct network_call *c) {
    if (c->owner_epoch != n->owner_epoch) return 0;
    if (c->scope == NETWORK_SCOPE_CONN)
        return n->raw.primary_known && c->primary_chain_epoch == n->primary_chain_epoch && !strcmp(c->path, n->raw.primary);
    if (c->scope == NETWORK_SCOPE_AP)
        return n->raw.specific_known && c->specific_chain_epoch == n->specific_chain_epoch && !strcmp(c->path, n->raw.specific);
    return 1;
}

static void cancel_stale_calls(struct tomoe_network *n) {
    struct sup_call **cur = &n->calls;
    while (*cur) {
        struct network_call *c = (struct network_call *)*cur;
        if (call_is_current(n, c)) { cur = &(*cur)->next; continue; }
        *cur = c->link.next;
        if (n->pending_count) n->pending_count--;
        sup_bus_slot_clear(&c->link.slot);
        free(c);
    }
}

static int pending_scope(const struct tomoe_network *n, enum network_scope scope, const char *path) {
    for (const struct sup_call *p = n->calls; p; p = p->next) {
        const struct network_call *c = (const struct network_call *)p;
        if (c->kind == NETWORK_CALL_GET_ALL && c->scope == scope &&
            (!path || !strcmp(c->path, path)) && call_is_current(n, c) &&
            ((scope == NETWORK_SCOPE_ROOT && c->state_epoch == n->state_epoch && c->primary_signal_epoch == n->primary_signal_epoch) ||
             (scope == NETWORK_SCOPE_CONN && c->type_epoch == n->type_epoch && c->specific_signal_epoch == n->specific_signal_epoch) ||
             (scope == NETWORK_SCOPE_AP && c->ssid_epoch == n->ssid_epoch && c->strength_epoch == n->strength_epoch)))
            return 1;
    }
    return 0;
}

static int async_reply(tomoe_bus_message *m, void *userdata);

static struct network_call *new_call(struct tomoe_network *n, int kind, enum network_scope scope) {
    struct network_call *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->kind = kind;
    c->scope = scope;
    c->network = n;
    c->owner_epoch = n->owner_epoch;
    c->primary_chain_epoch = n->primary_chain_epoch;
    c->primary_signal_epoch = n->primary_signal_epoch;
    c->specific_chain_epoch = n->specific_chain_epoch;
    c->specific_signal_epoch = n->specific_signal_epoch;
    c->state_epoch = n->state_epoch;
    c->type_epoch = n->type_epoch;
    c->ssid_epoch = n->ssid_epoch;
    c->strength_epoch = n->strength_epoch;
    memcpy(c->owner, n->owner, sizeof(c->owner));
    return c;
}

static int queue_owner(struct tomoe_network *n) {
    if (!n->bus) return 0;
    for (const struct sup_call *p = n->calls; p; p = p->next)
        if (((const struct network_call *)p)->kind == NETWORK_CALL_OWNER) return 0;
    struct network_call *c = new_call(n, NETWORK_CALL_OWNER, NETWORK_SCOPE_ROOT);
    if (!c) return -ENOMEM;
    int r = sup_bus_queue_call(n->bus, n->bus_disabled, &n->calls, &n->pending_count,
                               NETWORK_MAX_PENDING, &c->link, 1,
                               SUP_DBUS_NAME, SUP_DBUS_PATH, SUP_DBUS_NAME,
                               "GetNameOwner", async_reply, "s", NETWORK_NM);
    if (r == -EAGAIN || r == -ENOSPC) { n->need_owner = 1; return 0; }
    if (r >= 0) n->need_owner = 0;
    return r;
}

static int queue_get_all(struct tomoe_network *n, enum network_scope scope,
                         const char *path, const char *iface) {
    if (!n->bus || n->pending_count >= NETWORK_MAX_PENDING || pending_scope(n, scope, path))
        return -ENOSPC;
    struct network_call *c = new_call(n, NETWORK_CALL_GET_ALL, scope);
    if (!c) return -ENOMEM;
    if (sup_copy_bounded(c->path, sizeof(c->path), path, NETWORK_MAX_PATH) < 0) {
        free(c);
        return -E2BIG;
    }
    c->request_serial = sup_bump_u64(&n->next_request_serial);
    int r = sup_bus_queue_call(n->bus, n->bus_disabled, &n->calls, &n->pending_count,
                               NETWORK_MAX_PENDING, &c->link, 1,
                               NETWORK_NM, path, SUP_DBUS_PROPS, "GetAll",
                               async_reply, "s", iface);
    if (r >= 0) {
        if (scope == NETWORK_SCOPE_ROOT) n->need_root = 0;
        else if (scope == NETWORK_SCOPE_CONN) n->need_conn = 0;
        else n->need_ap = 0;
    }
    return r;
}

static void service_needs_cb(void *ctx) {
    struct tomoe_network *n = ctx;
    if (n->need_owner && !n->owner[0]) (void)queue_owner(n);
    if (n->need_root && !pending_scope(n, NETWORK_SCOPE_ROOT, NULL))
        (void)queue_get_all(n, NETWORK_SCOPE_ROOT, NETWORK_ROOT_PATH, NETWORK_ROOT_IFACE);
    if (!n->owner[0]) return;
    if (n->need_conn && n->raw.primary_known && !path_is_none(n->raw.primary) &&
        !pending_scope(n, NETWORK_SCOPE_CONN, n->raw.primary))
        (void)queue_get_all(n, NETWORK_SCOPE_CONN, n->raw.primary, NETWORK_CONN_IFACE);
    if (n->need_ap && n->raw.specific_known && !path_is_none(n->raw.specific) &&
        !pending_scope(n, NETWORK_SCOPE_AP, n->raw.specific))
        (void)queue_get_all(n, NETWORK_SCOPE_AP, n->raw.specific, NETWORK_AP_IFACE);
}

static void handle_owner_reply(struct network_call *c, tomoe_bus_message *m) {
    struct tomoe_network *n = c->network;
    if (c->owner_epoch != n->owner_epoch) return;
    if (sup_bus_reply_is_error(m)) { n->need_root = 1; return; }
    const char *owner = NULL;
    if (tomoe_message_read(m, "s", &owner) < 0 || !sup_valid_unique_name(owner)) {
        fallback_to_sysfs(n);
        return;
    }
    if (n->owner[0] && strcmp(n->owner, owner)) return;
    if (!n->owner[0]) reset_nm_values(n);
    memcpy(n->owner, owner, strlen(owner) + 1U);
    sup_bump_u64(&n->owner_epoch);
    cancel_stale_calls(n);
    n->need_owner = 0;
    n->need_root = 1;
}

static void handle_get_all_reply(struct network_call *c, tomoe_bus_message *m) {
    struct tomoe_network *n = c->network;
    if (!call_is_current(n, c)) return;
    if (sup_bus_reply_is_error(m)) {
        if (!n->owner[0] || !c->owner[0]) fallback_to_sysfs(n);
        else if (!n->nm_authoritative) start_sysfs(n);
        return;
    }
    const char *sender = tomoe_message_sender(m);
    if (!sender || !sup_valid_unique_name(sender)) return;
    if (n->owner[0] && strcmp(n->owner, sender)) return;
    if (!n->owner[0]) {
        memcpy(n->owner, sender, strlen(sender) + 1U);
        sup_bump_u64(&n->owner_epoch);
        cancel_stale_calls(n);
    }
    struct network_props props = {0};
    if (read_property_dict(m, &props) < 0) {
        if (!n->nm_authoritative) start_sysfs(n);
        return;
    }
    apply_values(n, c->scope, &props, 0, c);
}

static int owner_changed_signal(tomoe_bus_message *m, void *userdata) {
    struct tomoe_network *n = userdata;
    const char *old_o = NULL, *new_o = NULL;
    if (!sup_bus_parse_owner_change(m, NETWORK_NM, NULL, &old_o, &new_o)) return 1;
    if (n->owner[0] && old_o && *old_o && strcmp(n->owner, old_o)) return 1;
    if (new_o && *new_o) {
        sup_bump_u64(&n->owner_epoch);
        cancel_stale_calls(n);
        reset_nm_values(n);
        memcpy(n->owner, new_o, strlen(new_o) + 1U);
        n->need_owner = 0;
        n->need_root = 1;
        start_sysfs(n);
    } else {
        fallback_to_sysfs(n);
    }
    return 1;
}

static int properties_signal(tomoe_bus_message *m, void *userdata) {
    static const char *const inv_keys[] = {
        "State", "PrimaryConnection", "Type", "SpecificObject", "Ssid", "Strength"
    };
    struct tomoe_network *n = userdata;
    if (!sender_matches(n, m)) return 1;
    const char *path = tomoe_message_path(m), *iface = NULL;
    if (!path || tomoe_message_read(m, "s", &iface) < 0 || !iface) return 1;
    enum network_scope scope;
    if (!strcmp(iface, NETWORK_ROOT_IFACE) && !strcmp(path, NETWORK_ROOT_PATH))
        scope = NETWORK_SCOPE_ROOT;
    else if (!strcmp(iface, NETWORK_CONN_IFACE) && n->raw.primary_known && !strcmp(path, n->raw.primary))
        scope = NETWORK_SCOPE_CONN;
    else if (!strcmp(iface, NETWORK_AP_IFACE) && n->raw.specific_known && !strcmp(path, n->raw.specific))
        scope = NETWORK_SCOPE_AP;
    else return 1;
    struct network_props props = {0};
    unsigned inv = 0;
    if (read_property_dict(m, &props) < 0 ||
        sup_bus_read_str_array(m, NETWORK_MAX_DICT, NETWORK_MAX_TEXT, 1, inv_keys, 6, &inv) < 0)
        return 1;
    apply_values(n, scope, &props, inv, NULL);
    return 1;
}

static int legacy_state_signal(tomoe_bus_message *m, void *userdata) {
    struct tomoe_network *n = userdata;
    if (!sup_bus_path_is(m, NETWORK_ROOT_PATH) || !sender_matches(n, m)) return 1;
    uint32_t state = 0;
    if (tomoe_message_read(m, "u", &state) < 0) return 1;
    n->raw.state = state;
    n->raw.state_known = 1;
    n->state_epoch++;
    mark_nm_observed(n);
    return 1;
}

static int async_reply(tomoe_bus_message *m, void *userdata) {
    struct network_call *c = userdata;
    if (!c || !c->network) return 1;
    struct tomoe_network *n = c->network;
    tomoe_bus_slot *slot = c->link.slot;
    c->link.slot = NULL;
    sup_call_remove(&n->calls, &n->pending_count, &c->link);
    if (c->kind == NETWORK_CALL_OWNER) handle_owner_reply(c, m);
    else handle_get_all_reply(c, m);
    sup_bus_slot_clear(&slot);
    free(c);
    return 1;
}

static void close_bus(struct tomoe_network *n) {
    if (!n) return;
    sup_bus_slots_clear(n->matches, 3);
    sup_call_clear(&n->calls, &n->pending_count);
    sup_bus_close(&n->bus);
}

static void disconnect_bus_cb(void *ctx, int err) {
    (void)err;
    struct tomoe_network *n = ctx;
    n->bus_disabled = 1;
    close_bus(n);
    fallback_to_sysfs(n);
}

struct tomoe_network *tomoe_network_open(const char *sysfs_root, int *error) {
    if (!error) return NULL;
    *error = EINVAL;
    struct tomoe_network *n = calloc(1, sizeof(*n));
    if (!n) { *error = ENOMEM; return NULL; }
    const char *root = sysfs_root && *sysfs_root ? sysfs_root : NETWORK_DEFAULT_ROOT;
    if (!sup_bounded_string(root, NETWORK_MAX_PATH)) {
        free(n);
        *error = ENAMETOOLONG;
        return NULL;
    }
    memcpy(n->sysfs_root, root, strlen(root) + 1U);
    n->revision = 1;

    struct tomoe_bus *bus = NULL;
    if (tomoe_bus_open_system(&bus, SUP_SETUP_USEC) < 0) goto fallback;
    n->bus = bus;
    if (tomoe_bus_add_match(n->bus, &n->matches[0],
            "type='signal',sender='org.freedesktop.NetworkManager',interface='org.freedesktop.DBus.Properties',member='PropertiesChanged',path_namespace='/org/freedesktop/NetworkManager'",
            properties_signal, n) < 0 ||
        tomoe_bus_add_match(n->bus, &n->matches[1],
            "type='signal',sender='org.freedesktop.NetworkManager',path='/org/freedesktop/NetworkManager',interface='org.freedesktop.NetworkManager',member='StateChanged'",
            legacy_state_signal, n) < 0 ||
        tomoe_bus_add_match(n->bus, &n->matches[2],
            "type='signal',sender='org.freedesktop.DBus',path='/org/freedesktop/DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='org.freedesktop.NetworkManager'",
            owner_changed_signal, n) < 0) {
        close_bus(n);
        goto fallback;
    }
    n->need_owner = 1;
    if (queue_owner(n) < 0 || tomoe_bus_set_timeout(n->bus, SUP_REQUEST_USEC) < 0) {
        close_bus(n);
        goto fallback;
    }
    *error = 0;
    return n;

fallback:
    n->bus_disabled = 1;
    start_sysfs(n);
    *error = 0;
    return n;
}

int tomoe_network_poll(struct tomoe_network *n) {
    if (!n) return -EINVAL;
    n->changed = 0;
    service_needs_cb(n);
    sup_bus_poll_drain(&n->bus, service_needs_cb, disconnect_bus_cb, NULL, n);
    if (n->sysfs_enabled) {
        uint64_t now = sup_monotonic_usec();
        if (now >= n->sysfs_next_usec) {
            (void)read_sysfs(n);
            n->sysfs_next_usec = sup_deadline_after(now, SUP_SYSFS_INTERVAL_USEC);
        }
    }
    service_needs_cb(n);
    return n->changed ? 1 : 0;
}

int tomoe_network_fd(const struct tomoe_network *n) { return n ? sup_bus_fd(n->bus) : -1; }
unsigned tomoe_network_mask(const struct tomoe_network *n) { return n ? sup_bus_mask(n->bus) : 1U; }

int tomoe_network_timeout(const struct tomoe_network *n, int max_ms) {
    if (!n) return max_ms;
    uint64_t best = sup_call_min_deadline(n->calls, UINT64_MAX);
    if (n->sysfs_enabled && n->sysfs_next_usec < best) best = n->sysfs_next_usec;
    return sup_timeout_ms(best, max_ms);
}

void tomoe_network_close(struct tomoe_network *n) {
    if (!n) return;
    close_bus(n);
    free(n->snapshot);
    free(n);
}
