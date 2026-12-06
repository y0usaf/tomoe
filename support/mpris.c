#define _GNU_SOURCE

#include "mpris.h"
#include "common.h"

#include <inttypes.h>
#include <math.h>
#include <stdbool.h>

#define MPRIS_PREFIX "org.mpris.MediaPlayer2."
#define MPRIS_PATH "/org/mpris/MediaPlayer2"
#define MPRIS_PLAYER "org.mpris.MediaPlayer2.Player"

#define MPRIS_MAX_PLAYERS 64U
#define MPRIS_MAX_ALIASES 128U
#define MPRIS_MAX_ALIASES_PER_PLAYER 16U
#define MPRIS_MAX_PENDING 256U
#define MPRIS_MAX_NAME 255U
#define MPRIS_MAX_TEXT 4096U
#define MPRIS_MAX_DICT 64U
#define MPRIS_MAX_ARTISTS 32U

enum { PENDING_LIST_NAMES, PENDING_GET_OWNER, PENDING_GET_ALL, PENDING_GET_POSITION };
enum { INV_STATUS = 1U << 0, INV_VOLUME = 1U << 1, INV_METADATA = 1U << 2, INV_POSITION = 1U << 3 };

struct mpris_values {
    int status, volume, metadata, position;
    char status_text[MPRIS_MAX_TEXT + 1U];
    double volume_value;
    char title[MPRIS_MAX_TEXT + 1U], artist[MPRIS_MAX_TEXT + 1U];
    char album[MPRIS_MAX_TEXT + 1U], art_url[MPRIS_MAX_TEXT + 1U];
    uint64_t length;
    int64_t position_value;
};

struct mpris_alias {
    int used, need_owner;
    char name[MPRIS_MAX_NAME + 1U], owner[MPRIS_MAX_NAME + 1U];
    uint64_t epoch, order;
};

struct mpris_player {
    int used, need_all, need_position;
    char owner[MPRIS_MAX_NAME + 1U], player_name[MPRIS_MAX_NAME + 1U];
    uint64_t generation, activity, signal_serial;
    uint64_t status_epoch, volume_epoch, metadata_epoch, position_epoch;
    uint64_t status_read, volume_read, metadata_read, position_request;
    size_t aliases;
    char status[MPRIS_MAX_TEXT + 1U], title[MPRIS_MAX_TEXT + 1U];
    char artist[MPRIS_MAX_TEXT + 1U], album[MPRIS_MAX_TEXT + 1U], art_url[MPRIS_MAX_TEXT + 1U];
    uint64_t length;
    int64_t position;
    double volume;
};

struct mpris_call {
    struct sup_call link;
    int kind;
    struct tomoe_mpris *mpris;
    uint64_t request, alias_epoch, generation, signal_serial;
    uint64_t status_epoch, volume_epoch, metadata_epoch, position_epoch;
    char alias[MPRIS_MAX_NAME + 1U], owner[MPRIS_MAX_NAME + 1U];
};

struct public_values {
    int available;
    char player_name[MPRIS_MAX_NAME + 1U];
    char status[MPRIS_MAX_TEXT + 1U], title[MPRIS_MAX_TEXT + 1U];
    char artist[MPRIS_MAX_TEXT + 1U], album[MPRIS_MAX_TEXT + 1U], art_url[MPRIS_MAX_TEXT + 1U];
    uint64_t length;
    int64_t position;
    double volume;
};

struct tomoe_mpris {
    struct tomoe_bus *bus;
    tomoe_bus_slot *matches[3];
    struct mpris_alias *aliases[MPRIS_MAX_ALIASES];
    struct mpris_player *players[MPRIS_MAX_PLAYERS];
    struct sup_call *calls;
    size_t alias_count, player_count, pending_count;
    uint64_t alias_order, alias_epoch, next_generation, next_request, clock, revision;
    struct public_values last;
    int last_valid, available, failed, failure, changed;
    char *snapshot;
};

static int valid_alias_name(const char *s) {
    size_t pfx = sizeof(MPRIS_PREFIX) - 1U;
    return sup_bounded_string(s, MPRIS_MAX_NAME) && !strncmp(s, MPRIS_PREFIX, pfx) && s[pfx] != '\0';
}

static void mark_failed(struct tomoe_mpris *m, int result) {
    if (m->failed) return;
    m->failed = 1;
    m->failure = sup_positive_error(result);
    m->available = 0;
    for (size_t i = 0; i < MPRIS_MAX_ALIASES; i++) { free(m->aliases[i]); m->aliases[i] = NULL; }
    for (size_t i = 0; i < MPRIS_MAX_PLAYERS; i++) { free(m->players[i]); m->players[i] = NULL; }
    m->alias_count = m->player_count = 0;
    sup_revision_bump(&m->revision, &m->changed);
}

const char *tomoe_mpris_snapshot(struct tomoe_mpris *m) {
    if (!m) return NULL;
    struct sup_buf b = {0};
    const struct public_values *v = &m->last;
    int r = sup_buf_fmt(&b, "(:available %s :player-name ", v->available ? "t" : "nil");
    if (r >= 0) r = sup_buf_lisp_str(&b, v->player_name);
    if (r >= 0) r = sup_buf_lit(&b, " :status ");
    if (r >= 0) r = sup_buf_lisp_str(&b, v->status);
    if (r >= 0) r = sup_buf_lit(&b, " :title ");
    if (r >= 0) r = sup_buf_lisp_str(&b, v->title);
    if (r >= 0) r = sup_buf_lit(&b, " :artist ");
    if (r >= 0) r = sup_buf_lisp_str(&b, v->artist);
    if (r >= 0) r = sup_buf_lit(&b, " :album ");
    if (r >= 0) r = sup_buf_lisp_str(&b, v->album);
    if (r >= 0) r = sup_buf_lit(&b, " :art-url ");
    if (r >= 0) r = sup_buf_lisp_str(&b, v->art_url);
    if (r >= 0) r = sup_buf_fmt(&b, " :length %" PRIu64 " :position %" PRId64 " :volume ", v->length, v->position);
    if (r >= 0) r = sup_buf_double(&b, v->volume);
    if (r >= 0) r = sup_buf_lit(&b, ")");
    return sup_snapshot_commit(&m->snapshot, &b, r);
}

static struct mpris_alias *find_alias(struct tomoe_mpris *m, const char *name) {
    for (size_t i = 0; i < MPRIS_MAX_ALIASES; i++)
        if (m->aliases[i] && m->aliases[i]->used && !strcmp(m->aliases[i]->name, name))
            return m->aliases[i];
    return NULL;
}

static struct mpris_player *find_player_owner(struct tomoe_mpris *m, const char *owner) {
    for (size_t i = 0; i < MPRIS_MAX_PLAYERS; i++)
        if (m->players[i] && m->players[i]->used && !strcmp(m->players[i]->owner, owner))
            return m->players[i];
    return NULL;
}

static struct mpris_player *find_player_sender(struct tomoe_mpris *m, const char *sender) {
    if (!sender) return NULL;
    if (sup_valid_unique_name(sender)) return find_player_owner(m, sender);
    if (valid_alias_name(sender)) {
        struct mpris_alias *a = find_alias(m, sender);
        return a && *a->owner ? find_player_owner(m, a->owner) : NULL;
    }
    return NULL;
}

static void player_recompute_name(struct tomoe_mpris *m, struct mpris_player *p) {
    char best[MPRIS_MAX_NAME + 1U] = "";
    uint64_t best_order = UINT64_MAX;
    size_t pfx = sizeof(MPRIS_PREFIX) - 1U;
    for (size_t i = 0; i < MPRIS_MAX_ALIASES; i++) {
        struct mpris_alias *a = m->aliases[i];
        if (!a || !a->used || strcmp(a->owner, p->owner)) continue;
        if (a->order < best_order || (a->order == best_order && strcmp(a->name, best) < 0)) {
            best_order = a->order;
            size_t len = strlen(a->name + pfx);
            memcpy(best, a->name + pfx, len + 1U);
        }
    }
    memcpy(p->player_name, best, sizeof(p->player_name));
}

static void remove_alias_from_player(struct tomoe_mpris *m, struct mpris_alias *a) {
    if (!a || !*a->owner) return;
    struct mpris_player *p = find_player_owner(m, a->owner);
    a->owner[0] = '\0';
    if (!p) return;
    if (p->aliases) p->aliases--;
    if (!p->aliases) {
        for (size_t i = 0; i < MPRIS_MAX_PLAYERS; i++)
            if (m->players[i] == p) { m->players[i] = NULL; break; }
        free(p);
        if (m->player_count) m->player_count--;
    } else {
        player_recompute_name(m, p);
    }
}

static struct mpris_player *attach_alias(struct tomoe_mpris *m, struct mpris_alias *a, const char *owner) {
    if (!a || !sup_valid_unique_name(owner)) return NULL;
    a->need_owner = 0;
    if (a->owner[0] && !strcmp(a->owner, owner)) {
        struct mpris_player *ex = find_player_owner(m, owner);
        if (ex) player_recompute_name(m, ex);
        return ex;
    }
    if (a->owner[0]) remove_alias_from_player(m, a);
    struct mpris_player *p = find_player_owner(m, owner);
    if (!p) {
        if (m->player_count >= MPRIS_MAX_PLAYERS) return NULL;
        for (size_t i = 0; i < MPRIS_MAX_PLAYERS; i++) {
            if (m->players[i]) continue;
            p = calloc(1, sizeof(*p));
            if (!p) return NULL;
            m->players[i] = p;
            p->used = 1;
            memcpy(p->owner, owner, strlen(owner) + 1U);
            p->generation = sup_bump_u64(&m->next_generation);
            p->volume = 1.0;
            m->player_count++;
            break;
        }
    }
    if (!p || p->aliases >= MPRIS_MAX_ALIASES_PER_PLAYER) return NULL;
    memcpy(a->owner, owner, strlen(owner) + 1U);
    a->order = sup_bump_u64(&m->alias_order);
    p->aliases++;
    player_recompute_name(m, p);
    if (p->aliases == 1U) {
        p->activity = ++m->clock;
        p->need_all = 1;
    }
    return p;
}

static struct mpris_alias *create_alias(struct tomoe_mpris *m, const char *name) {
    struct mpris_alias *a = find_alias(m, name);
    if (a) return a;
    if (!valid_alias_name(name) || m->alias_count >= MPRIS_MAX_ALIASES) return NULL;
    for (size_t i = 0; i < MPRIS_MAX_ALIASES; i++) {
        if (m->aliases[i]) continue;
        a = calloc(1, sizeof(*a));
        if (!a) return NULL;
        m->aliases[i] = a;
        a->used = 1;
        memcpy(a->name, name, strlen(name) + 1U);
        a->epoch = sup_bump_u64(&m->alias_epoch);
        a->need_owner = 1;
        m->alias_count++;
        return a;
    }
    return NULL;
}

static void retire_alias(struct tomoe_mpris *m, struct mpris_alias *a) {
    if (!a || !a->used) return;
    remove_alias_from_player(m, a);
    for (size_t i = 0; i < MPRIS_MAX_ALIASES; i++)
        if (m->aliases[i] == a) { m->aliases[i] = NULL; break; }
    free(a);
    if (m->alias_count) m->alias_count--;
}

struct meta_ctx {
    struct mpris_values *v;
    size_t artist_count, artist_len;
};

static int append_artist(struct meta_ctx *mc, const char *artist) {
    if (!sup_bounded_string(artist, MPRIS_MAX_TEXT)) return -E2BIG;
    size_t alen = strlen(artist), sep = mc->artist_count ? 2U : 0U;
    size_t cap = sizeof(mc->v->artist);
    if (sep > cap - 1U - mc->artist_len || alen > cap - 1U - mc->artist_len - sep) return -E2BIG;
    if (sep) { mc->v->artist[mc->artist_len++] = ','; mc->v->artist[mc->artist_len++] = ' '; }
    memcpy(mc->v->artist + mc->artist_len, artist, alen);
    mc->artist_len += alen;
    mc->v->artist[mc->artist_len] = '\0';
    mc->artist_count++;
    return 0;
}

static int read_bus_str(tomoe_bus_message *m, char *dst, size_t cap) {
    const char *s = NULL;
    if (tomoe_message_read(m, "s", &s) < 0 || sup_copy_bounded(dst, cap, s, cap - 1U) < 0)
        return -EBADMSG;
    return 1;
}

static int meta_dict_cb(tomoe_bus_message *m, const char *key,
                        char bt, const char *bc, void *ctx) {
    (void)bc;
    struct meta_ctx *mc = ctx;
    if (bt == 's') {
        if (!strcmp(key, "xesam:title")) return read_bus_str(m, mc->v->title, sizeof(mc->v->title));
        if (!strcmp(key, "xesam:album")) return read_bus_str(m, mc->v->album, sizeof(mc->v->album));
        if (!strcmp(key, "mpris:artUrl")) return read_bus_str(m, mc->v->art_url, sizeof(mc->v->art_url));
        if (!strcmp(key, "xesam:artist")) {
            const char *s = NULL;
            if (tomoe_message_read(m, "s", &s) < 0 || append_artist(mc, s) < 0) return -EBADMSG;
            return 1;
        }
    } else if (bt == 'a' && !strcmp(key, "xesam:artist")) {
        int r = tomoe_message_enter_container(m, 'a', "s");
        if (r < 0) return r;
        const char *s = NULL;
        while ((r = tomoe_message_read(m, "s", &s)) > 0)
            if (mc->artist_count >= MPRIS_MAX_ARTISTS || append_artist(mc, s) < 0) return -EBADMSG;
        if (r < 0 || tomoe_message_exit_container(m) < 0) return r < 0 ? r : -EBADMSG;
        return 1;
    } else if (!strcmp(key, "mpris:length") && (bt == 'x' || bt == 't' || bt == 'd')) {
        long double micros = 0.0L;
        if (bt == 'x') {
            int64_t val = 0;
            int r = tomoe_message_read(m, "x", &val);
            if (r < 0) return r;
            micros = (long double)val;
        } else if (bt == 't') {
            uint64_t val = 0;
            int r = tomoe_message_read(m, "t", &val);
            if (r < 0) return r;
            micros = (long double)val;
        } else {
            double val = 0.0;
            int r = tomoe_message_read(m, "d", &val);
            if (r < 0) return r;
            if (!isfinite(val)) return -EBADMSG;
            micros = (long double)val;
        }
        if (micros < 0.0L) micros = 0.0L;
        uint64_t us = micros >= (long double)UINT64_MAX ? UINT64_MAX : (uint64_t)micros;
        mc->v->length = us / 1000000ULL;
        return 1;
    }
    return 0;
}

static int mpris_dict_cb(tomoe_bus_message *m, const char *key,
                         char bt, const char *bc, void *ctx) {
    (void)bc;
    struct mpris_values *v = ctx;
    if (!strcmp(key, "PlaybackStatus") && bt == 's') {
        int r = read_bus_str(m, v->status_text, sizeof(v->status_text));
        if (r < 0) return r;
        v->status = 1;
        return 1;
    }
    if (!strcmp(key, "Volume") && bt == 'd') {
        int r = tomoe_message_read(m, "d", &v->volume_value);
        if (r < 0 || !isfinite(v->volume_value)) return -EBADMSG;
        v->volume = 1;
        return 1;
    }
    if (!strcmp(key, "Position") && bt == 'x') {
        int r = tomoe_message_read(m, "x", &v->position_value);
        if (r < 0) return r;
        v->position = 1;
        return 1;
    }
    if (!strcmp(key, "Metadata") && bt == 'a') {
        v->title[0] = v->artist[0] = v->album[0] = v->art_url[0] = '\0';
        v->length = 0;
        struct meta_ctx mc = { .v = v };
        int r = sup_bus_walk_dict(m, MPRIS_MAX_DICT, MPRIS_MAX_TEXT, -EBADMSG, 0, meta_dict_cb, &mc);
        if (r < 0) return r;
        v->metadata = 1;
        return 1;
    }
    return 0;
}

static int read_property_dict(tomoe_bus_message *m, struct mpris_values *v) {
    return sup_bus_walk_dict(m, MPRIS_MAX_DICT, MPRIS_MAX_TEXT, -EBADMSG, 0, mpris_dict_cb, v);
}

static int async_reply(tomoe_bus_message *m, void *userdata);

static int queue_call(struct tomoe_mpris *m, struct mpris_call *c, const char *dest,
                      const char *iface, const char *member, const char *types, ...) {
    if (!m->bus || m->failed || m->pending_count >= MPRIS_MAX_PENDING) {
        free(c);
        return -ENOSPC;
    }
    c->mpris = m;
    c->request = sup_bump_u64(&m->next_request);
    c->link.deadline_usec = sup_deadline_after(sup_monotonic_usec(), SUP_REQUEST_USEC);
    c->link.next = m->calls;
    m->calls = &c->link;
    m->pending_count++;
    va_list ap;
    va_start(ap, types);
    int r = tomoe_bus_call_asyncv(m->bus, NULL, dest,
                                  !strcmp(iface, SUP_DBUS_NAME) ? SUP_DBUS_PATH : MPRIS_PATH,
                                  iface, member, async_reply, c, types, ap);
    va_end(ap);
    if (r < 0) { sup_call_remove(&m->calls, &m->pending_count, &c->link); free(c); }
    return r;
}

static int queue_get_owner(struct tomoe_mpris *m, struct mpris_alias *a) {
    if (!a || !a->used || m->pending_count >= MPRIS_MAX_PENDING) return -ENOSPC;
    for (const struct sup_call *p = m->calls; p; p = p->next) {
        const struct mpris_call *c = (const struct mpris_call *)p;
        if (c->kind == PENDING_GET_OWNER && c->alias_epoch == a->epoch && !strcmp(c->alias, a->name))
            return -ENOSPC;
    }
    struct mpris_call *c = calloc(1, sizeof(*c));
    if (!c) return -ENOMEM;
    c->kind = PENDING_GET_OWNER;
    c->alias_epoch = a->epoch;
    memcpy(c->alias, a->name, sizeof(c->alias));
    int r = queue_call(m, c, SUP_DBUS_NAME, SUP_DBUS_NAME, "GetNameOwner", "s", a->name);
    if (r >= 0) a->need_owner = 0;
    return r;
}

static int queue_get_all(struct tomoe_mpris *m, struct mpris_player *p) {
    if (!p || !p->used) return 0;
    if (m->pending_count >= MPRIS_MAX_PENDING) return -ENOSPC;
    struct mpris_call *c = calloc(1, sizeof(*c));
    if (!c) return -ENOMEM;
    c->kind = PENDING_GET_ALL;
    c->generation = p->generation;
    c->signal_serial = p->signal_serial;
    c->status_epoch = p->status_epoch;
    c->volume_epoch = p->volume_epoch;
    c->metadata_epoch = p->metadata_epoch;
    c->position_epoch = p->position_epoch;
    memcpy(c->owner, p->owner, sizeof(c->owner));
    int r = queue_call(m, c, p->owner, SUP_DBUS_PROPS, "GetAll", "s", MPRIS_PLAYER);
    if (r >= 0) p->need_all = 0;
    return r;
}

static int queue_position(struct tomoe_mpris *m, struct mpris_player *p) {
    if (!p || !p->used) return 0;
    if (m->pending_count >= MPRIS_MAX_PENDING) return -ENOSPC;
    struct mpris_call *c = calloc(1, sizeof(*c));
    if (!c) return -ENOMEM;
    c->kind = PENDING_GET_POSITION;
    c->generation = p->generation;
    c->signal_serial = p->signal_serial;
    c->position_epoch = p->position_epoch;
    memcpy(c->owner, p->owner, sizeof(c->owner));
    int r = queue_call(m, c, p->owner, SUP_DBUS_PROPS, "Get", "ss", MPRIS_PLAYER, "Position");
    if (r >= 0) { p->position_request = c->request; p->need_position = 0; }
    return r;
}

static struct mpris_player *selected_player(struct tomoe_mpris *m) {
    struct mpris_player *sel = NULL;
    for (size_t i = 0; i < MPRIS_MAX_PLAYERS; i++) {
        struct mpris_player *cand = m->players[i];
        if (!cand || !cand->used) continue;
        int cp = !strcmp(cand->status, "Playing");
        int sp = sel && !strcmp(sel->status, "Playing");
        if (!sel || cp > sp || (cp == sp && (cand->activity > sel->activity ||
            (cand->activity == sel->activity && strcmp(cand->player_name, sel->player_name) < 0))))
            sel = cand;
    }
    return sel;
}

static void refresh_public(struct tomoe_mpris *m) {
    struct public_values v = { .available = m->available, .volume = 1.0 };
    struct mpris_player *p = selected_player(m);
    if (p) {
        memcpy(v.player_name, p->player_name, sizeof(v.player_name));
        memcpy(v.status, p->status, sizeof(v.status));
        memcpy(v.title, p->title, sizeof(v.title));
        memcpy(v.artist, p->artist, sizeof(v.artist));
        memcpy(v.album, p->album, sizeof(v.album));
        memcpy(v.art_url, p->art_url, sizeof(v.art_url));
        v.length = p->length;
        v.position = p->position < 0 ? 0 : p->position / 1000000;
        v.volume = isfinite(p->volume) ? p->volume : 1.0;
    }
    if (!m->last_valid || v.available != m->last.available ||
        strcmp(v.player_name, m->last.player_name) || strcmp(v.status, m->last.status) ||
        strcmp(v.title, m->last.title) || strcmp(v.artist, m->last.artist) ||
        strcmp(v.album, m->last.album) || strcmp(v.art_url, m->last.art_url) ||
        v.length != m->last.length || v.position != m->last.position || v.volume != m->last.volume) {
        m->last = v;
        m->last_valid = 1;
        sup_revision_bump(&m->revision, &m->changed);
    }
}

static int name_owner_signal(tomoe_bus_message *msg, void *userdata) {
    struct tomoe_mpris *m = userdata;
    const char *name = NULL, *old_o = NULL, *new_o = NULL;
    if (!sup_bus_parse_owner_change(msg, NULL, &name, &old_o, &new_o) || !valid_alias_name(name))
        return 1;
    struct mpris_alias *a = create_alias(m, name);
    if (!a) return 1;
    a->epoch = sup_bump_u64(&m->alias_epoch);
    if (a->owner[0] && (!old_o || strcmp(a->owner, old_o))) return 1;
    remove_alias_from_player(m, a);
    if (new_o && *new_o) {
        a->need_owner = 0;
        int was_new = !find_player_owner(m, new_o);
        struct mpris_player *p = attach_alias(m, a, new_o);
        if (p && (was_new || p->aliases == 1U)) (void)queue_get_all(m, p);
    } else {
        retire_alias(m, a);
    }
    return 1;
}

static int properties_signal(tomoe_bus_message *msg, void *userdata) {
    static const char *const inv_keys[] = { "PlaybackStatus", "Volume", "Metadata", "Position" };
    struct tomoe_mpris *m = userdata;
    if (!sup_bus_path_is(msg, MPRIS_PATH)) return 1;
    struct mpris_player *p = find_player_sender(m, tomoe_message_sender(msg));
    if (!p) return 1;
    const char *iface = NULL;
    if (tomoe_message_read(msg, "s", &iface) < 0 || !iface || strcmp(iface, MPRIS_PLAYER)) return 1;
    struct mpris_values v = {0};
    unsigned inv = 0;
    if (read_property_dict(msg, &v) < 0 ||
        sup_bus_read_str_array(msg, 16U, MPRIS_MAX_TEXT, 1, inv_keys, 4, &inv) < 0)
        return 1;
    if (!v.status && !v.volume && !v.metadata && !v.position && !inv) {
        p->signal_serial++;
        p->activity = sup_bump_u64(&m->clock);
        return 1;
    }
    int need_all = (inv & (INV_STATUS | INV_VOLUME | INV_METADATA)) != 0;
    int need_pos = v.position || v.metadata || v.status ||
                   (inv & (INV_POSITION | INV_METADATA | INV_STATUS)) != 0;
    if (v.status || (inv & INV_STATUS)) p->status_epoch++;
    if (v.volume || (inv & INV_VOLUME)) p->volume_epoch++;
    if (v.metadata || (inv & INV_METADATA)) p->metadata_epoch++;
    if (need_pos) p->position_epoch++;
    p->signal_serial++;
    if (v.status) memcpy(p->status, v.status_text, sizeof(p->status));
    if (v.volume) p->volume = v.volume_value;
    if (v.metadata) {
        memcpy(p->title, v.title, sizeof(p->title));
        memcpy(p->artist, v.artist, sizeof(p->artist));
        memcpy(p->album, v.album, sizeof(p->album));
        memcpy(p->art_url, v.art_url, sizeof(p->art_url));
        p->length = v.length;
        p->position = 0;
    }
    if (v.position) {
        p->position = v.position_value < 0 ? 0 : v.position_value;
        p->need_position = 0;
    } else if (need_pos) {
        p->need_position = 1;
    }
    if (need_all) p->need_all = 1;
    p->activity = sup_bump_u64(&m->clock);
    if (p->need_all) (void)queue_get_all(m, p);
    if (p->need_position) (void)queue_position(m, p);
    return 1;
}

static int seeked_signal(tomoe_bus_message *msg, void *userdata) {
    struct tomoe_mpris *m = userdata;
    if (!sup_bus_path_is(msg, MPRIS_PATH)) return 1;
    struct mpris_player *p = find_player_sender(m, tomoe_message_sender(msg));
    int64_t pos = 0;
    if (!p || tomoe_message_read(msg, "x", &pos) < 0) return 1;
    p->position_epoch++;
    p->signal_serial++;
    p->position = pos < 0 ? 0 : pos;
    p->need_position = 0;
    p->activity = sup_bump_u64(&m->clock);
    return 1;
}

static int async_reply(tomoe_bus_message *msg, void *userdata) {
    struct mpris_call *c = userdata;
    struct tomoe_mpris *m = c ? c->mpris : NULL;
    if (!c || !m) return 1;
    sup_call_remove(&m->calls, &m->pending_count, &c->link);

    if (c->kind == PENDING_LIST_NAMES) {
        if (!sup_bus_reply_is_error(msg) && tomoe_message_enter_container(msg, 'a', "s") > 0) {
            size_t count = 0;
            const char *name = NULL;
            while (tomoe_message_read(msg, "s", &name) > 0 && ++count <= 1024U) {
                if (!valid_alias_name(name)) continue;
                struct mpris_alias *a = create_alias(m, name);
                if (a) (void)queue_get_owner(m, a);
            }
            (void)tomoe_message_exit_container(msg);
        }
    } else if (c->kind == PENDING_GET_OWNER) {
        struct mpris_alias *a = find_alias(m, c->alias);
        if (a && a->epoch == c->alias_epoch) {
            const char *err = msg ? tomoe_message_error(msg) : NULL;
            const char *owner = NULL;
            if (err) {
                if (!strcmp(err, "org.freedesktop.DBus.Error.NameHasNoOwner")) retire_alias(m, a);
            } else if (tomoe_message_read(msg, "s", &owner) >= 0 && sup_valid_unique_name(owner)) {
                int was_new = !find_player_owner(m, owner);
                struct mpris_player *p = attach_alias(m, a, owner);
                if (p && (was_new || p->aliases == 1U)) (void)queue_get_all(m, p);
            }
        }
    } else if (c->kind == PENDING_GET_ALL && !sup_bus_reply_is_error(msg)) {
        struct mpris_player *p = find_player_owner(m, c->owner);
        struct mpris_values v = {0};
        if (p && p->generation == c->generation && read_property_dict(msg, &v) >= 0) {
            int need_pos = 0;
            if (v.status && p->status_epoch == c->status_epoch && p->status_read < c->request) {
                p->status_read = c->request;
                memcpy(p->status, v.status_text, sizeof(p->status));
                if (p->position_epoch == c->position_epoch) need_pos = 1;
            }
            if (v.volume && p->volume_epoch == c->volume_epoch && p->volume_read < c->request) {
                p->volume_read = c->request;
                p->volume = v.volume_value;
            }
            if (v.metadata && p->metadata_epoch == c->metadata_epoch && p->metadata_read < c->request) {
                p->metadata_read = c->request;
                memcpy(p->title, v.title, sizeof(p->title));
                memcpy(p->artist, v.artist, sizeof(p->artist));
                memcpy(p->album, v.album, sizeof(p->album));
                memcpy(p->art_url, v.art_url, sizeof(p->art_url));
                p->length = v.length;
                if (p->position_epoch == c->position_epoch) need_pos = 1;
            }
            if (v.position && p->position_epoch == c->position_epoch)
                p->position = v.position_value < 0 ? 0 : v.position_value;
            if (need_pos) p->need_position = 1;
            if (p->need_position) (void)queue_position(m, p);
            if (p->need_all) (void)queue_get_all(m, p);
        }
    } else if (c->kind == PENDING_GET_POSITION && !sup_bus_reply_is_error(msg)) {
        struct mpris_player *p = find_player_owner(m, c->owner);
        char vt = 0, bt = 0;
        const char *vc = NULL, *bc = NULL;
        int64_t pos = 0;
        if (p && p->generation == c->generation &&
            tomoe_message_peek_type(msg, &vt, &vc) > 0 && vt == 'v' && vc &&
            tomoe_message_enter_container(msg, 'v', vc) >= 0 &&
            tomoe_message_peek_type(msg, &bt, &bc) > 0 && bt == 'x' &&
            tomoe_message_read(msg, "x", &pos) >= 0 &&
            tomoe_message_exit_container(msg) >= 0) {
            if (!p->need_position && p->position_epoch == c->position_epoch &&
                p->position_request == c->request) {
                p->position = pos < 0 ? 0 : pos;
                p->need_position = 0;
            }
            if (p->need_position) (void)queue_position(m, p);
        }
    }
    free(c);
    return 1;
}

static void service_pending_cb(void *ctx) {
    struct tomoe_mpris *m = ctx;
    for (size_t i = 0; i < MPRIS_MAX_ALIASES; i++) {
        struct mpris_alias *a = m->aliases[i];
        if (!a || !a->used || !a->need_owner) continue;
        (void)queue_get_owner(m, a);
        if (m->pending_count >= MPRIS_MAX_PENDING) return;
    }
    for (size_t i = 0; i < MPRIS_MAX_PLAYERS; i++) {
        struct mpris_player *p = m->players[i];
        if (!p || !p->used) continue;
        if (p->need_all) (void)queue_get_all(m, p);
        if (p->need_position) (void)queue_position(m, p);
        if (m->pending_count >= MPRIS_MAX_PENDING) break;
    }
}

static void close_bus(struct tomoe_mpris *m) {
    if (!m) return;
    sup_bus_slots_clear(m->matches, 3);
    sup_call_clear(&m->calls, &m->pending_count);
    sup_bus_close(&m->bus);
}

struct tomoe_mpris *tomoe_mpris_open(int *error) {
    if (!error) return NULL;
    *error = EINVAL;
    struct tomoe_mpris *m = calloc(1, sizeof(*m));
    if (!m) { *error = ENOMEM; return NULL; }
    m->available = 1;
    m->revision = 1;
    m->last.available = 1;
    m->last.volume = 1.0;
    m->last_valid = 1;

    struct tomoe_bus *bus = NULL;
    int r = tomoe_bus_open_session(&bus, SUP_SETUP_USEC);
    if (r < 0) goto failed;
    m->bus = bus;
    if ((r = tomoe_bus_add_match(m->bus, &m->matches[0],
            "type='signal',sender='org.freedesktop.DBus',path='/org/freedesktop/DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0namespace='org.mpris.MediaPlayer2'",
            name_owner_signal, m)) < 0 ||
        (r = tomoe_bus_add_match(m->bus, &m->matches[1],
            "type='signal',path='/org/mpris/MediaPlayer2',interface='org.freedesktop.DBus.Properties',member='PropertiesChanged'",
            properties_signal, m)) < 0 ||
        (r = tomoe_bus_add_match(m->bus, &m->matches[2],
            "type='signal',path='/org/mpris/MediaPlayer2',interface='org.mpris.MediaPlayer2.Player',member='Seeked'",
            seeked_signal, m)) < 0)
        goto failed;
    struct mpris_call *lc = calloc(1, sizeof(*lc));
    if (!lc) { r = -ENOMEM; goto failed; }
    lc->kind = PENDING_LIST_NAMES;
    if ((r = queue_call(m, lc, SUP_DBUS_NAME, SUP_DBUS_NAME, "ListNames", "")) < 0 ||
        (r = tomoe_bus_set_timeout(m->bus, SUP_REQUEST_USEC)) < 0)
        goto failed;
    *error = 0;
    return m;

failed:
    close_bus(m);
    free(m);
    *error = sup_positive_error(r);
    return NULL;
}

static void mpris_err(void *ctx, int err) { mark_failed(ctx, err); }
static int mpris_stopped(void *ctx) { return ((struct tomoe_mpris *)ctx)->failed; }

int tomoe_mpris_poll(struct tomoe_mpris *m) {
    if (!m) return -EINVAL;
    if (m->failed) { int f = m->failure; close_bus(m); return -f; }
    m->changed = 0;
    service_pending_cb(m);
    sup_bus_poll_drain(&m->bus, service_pending_cb, mpris_err, mpris_stopped, m);
    if (m->failed) { refresh_public(m); int f = m->failure; close_bus(m); return -f; }
    service_pending_cb(m);
    refresh_public(m);
    return m->changed ? 1 : 0;
}

int tomoe_mpris_fd(const struct tomoe_mpris *m) { return m ? sup_bus_fd(m->bus) : -1; }
unsigned tomoe_mpris_mask(const struct tomoe_mpris *m) { return m ? sup_bus_mask(m->bus) : 1U; }

int tomoe_mpris_timeout(const struct tomoe_mpris *m, int max_ms) {
    if (!m) return max_ms;
    return sup_timeout_ms(sup_call_min_deadline(m->calls, UINT64_MAX), max_ms);
}

int tomoe_mpris_control(struct tomoe_mpris *m, const char *method) {
    struct mpris_player *p = m && m->bus ? selected_player(m) : NULL;
    if (!p) return 0;
    if (tomoe_bus_call_async(m->bus, NULL, p->owner, MPRIS_PATH, MPRIS_PLAYER,
                             method, NULL, NULL, "") < 0)
        return -1;
    return tomoe_bus_flush(m->bus) < 0 ? -1 : 1;
}

void tomoe_mpris_close(struct tomoe_mpris *m) {
    if (!m) return;
    close_bus(m);
    for (size_t i = 0; i < MPRIS_MAX_ALIASES; i++) free(m->aliases[i]);
    for (size_t i = 0; i < MPRIS_MAX_PLAYERS; i++) free(m->players[i]);
    free(m->snapshot);
    free(m);
}
