#include "internal.h"
#include "pv.h"
#include "policy.h"
#include "ui.h"
#include "ui-assets.h"
#include "css/css.h"

#include <errno.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    UI_PLAN_CACHE = 256,
    UI_ARENA_BLOCK = 16384,
    UI_MAX_PLANS = 64,
    UI_MAX_SURFACE_BYTES = 16 * 1024 * 1024,
    UI_MAX_TOTAL_BYTES = 32 * 1024 * 1024
};

struct ui_arena_block {
    struct ui_arena_block *next;
    size_t used, size;
    unsigned char data[];
};

static struct ui_arena_block *ui_arena;
static struct tomoe *ui_server;

static const long double ui_pi = 3.14159265358979323846264338327950288L;

static void *arena_alloc(size_t size);
static void arena_reset(void);
static char *arena_duplicate(const char *text);
static char *arena_lower(const char *text);

#define UI_MAX_SHEETS 64
#define UI_MAX_SHEET_BYTES 65536
#define UI_MAX_SHEET_WATCHES 32

struct ui_sheet_item {
    char *owner, *name, *layer;
    enum css_origin origin;
    char *path, *dir, *base;
    char *css;
    size_t len;
};

struct ui_sheet_watch {
    int wd;
    char *dir;
};

static struct ui_sheet_item active_sheets[UI_MAX_SHEETS];
static size_t active_sheet_count;
static bool active_theme_dark = true;
static bool active_reduced_motion = false;
static uint64_t active_sheet_hash = 1;
static uint64_t sheet_reload_version = 0;
static int sheet_inotify_fd = -1;
static struct wl_event_source *sheet_inotify_source = NULL;
static struct ui_sheet_watch sheet_watches[UI_MAX_SHEET_WATCHES];
static size_t sheet_watch_count = 0;

static double layout_monotonic_seconds(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

static uint64_t hash_bytes64(uint64_t h, const void *data, size_t len) {
    const unsigned char *p = data;
    for (size_t i = 0; i < len; i++)
        h = (h ^ p[i]) * UINT64_C(1099511628211);
    return h;
}

static uint64_t hash_cstr64(uint64_t h, const char *s) {
    if (!s) return h ^ 0xffu;
    return hash_bytes64(h, s, strlen(s) + 1);
}

static char *read_sheet_file(const char *path, size_t *len_out) {
    *len_out = 0;
    if (!path || !*path) return NULL;
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return NULL;
    if (st.st_size < 0 || (uint64_t)st.st_size > UI_MAX_SHEET_BYTES) return NULL;
    size_t sz = (size_t)st.st_size;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *buf = malloc(sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = sz ? fread(buf, 1, sz, f) : 0;
    fclose(f);
    if (got != sz || memchr(buf, 0, sz) != NULL) { free(buf); return NULL; }
    buf[sz] = '\0';
    *len_out = sz;
    return buf;
}

static size_t assemble_sheet_descs(struct css_sheet_desc *out, size_t cap, bool dark) {
    size_t n = 0;
    size_t len = 0;
    const char *ua = css_builtin_sheet(CSS_BUILTIN_UA, &len);
    if (ua && n < cap)
        out[n++] = (struct css_sheet_desc){ "tomoe", "ua", NULL, CSS_ORIGIN_UA, ua, len };
    const char *kit = css_builtin_sheet(CSS_BUILTIN_KIT, &len);
    if (kit && n < cap)
        out[n++] = (struct css_sheet_desc){ "tomoe", "kit", NULL, CSS_ORIGIN_KIT, kit, len };
    const char *thm = css_builtin_sheet(dark ? CSS_BUILTIN_THEME_DARK : CSS_BUILTIN_THEME_LIGHT, &len);
    if (thm && n < cap)
        out[n++] = (struct css_sheet_desc){ "tomoe", dark ? "theme-dark" : "theme-light",
            NULL, CSS_ORIGIN_THEME, thm, len };
    for (size_t i = 0; i < active_sheet_count && n < cap; i++) {
        const struct ui_sheet_item *it = &active_sheets[i];
        if (it->origin != CSS_ORIGIN_THEME || !it->css) continue;
        out[n++] = (struct css_sheet_desc){ it->owner, it->name, NULL, CSS_ORIGIN_THEME, it->css, it->len };
    }
    for (size_t i = 0; i < active_sheet_count && n < cap; i++) {
        const struct ui_sheet_item *it = &active_sheets[i];
        if (it->origin == CSS_ORIGIN_THEME || !it->css) continue;
        out[n++] = (struct css_sheet_desc){ it->owner, it->name, it->layer, CSS_ORIGIN_AUTHOR, it->css, it->len };
    }
    return n;
}

static uint64_t recompute_sheet_hash(void) {
    uint64_t h = UINT64_C(14695981039346656037);
    uint8_t flags = (active_theme_dark ? 1u : 0u) | (active_reduced_motion ? 2u : 0u);
    h = hash_bytes64(h, &flags, 1);
    h = hash_bytes64(h, &sheet_reload_version, sizeof(sheet_reload_version));
    for (size_t i = 0; i < active_sheet_count; i++) {
        const struct ui_sheet_item *it = &active_sheets[i];
        uint8_t org = (uint8_t)it->origin;
        h = hash_bytes64(h, &org, 1);
        h = hash_cstr64(h, it->owner);
        h = hash_cstr64(h, it->name);
        h = hash_cstr64(h, it->layer);
        if (it->css) h = hash_bytes64(h, it->css, it->len);
    }
    active_sheet_hash = h ? h : 1;
    return active_sheet_hash;
}

static void sheet_watches_close(void) {
    if (sheet_inotify_source) {
        wl_event_source_remove(sheet_inotify_source);
        sheet_inotify_source = NULL;
    }
    if (sheet_inotify_fd >= 0) {
        close(sheet_inotify_fd);
        sheet_inotify_fd = -1;
    }
    for (size_t i = 0; i < sheet_watch_count; i++) {
        free(sheet_watches[i].dir);
        sheet_watches[i].dir = NULL;
        sheet_watches[i].wd = -1;
    }
    sheet_watch_count = 0;
}

static void invalidate_dom_plan_cache(void);

static int sheet_inotify_callback(int fd, uint32_t mask, void *data) {
    (void)mask;
    (void)data;
    _Alignas(struct inotify_event) char buf[4096];
    bool any_changed = false;
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        for (char *p = buf; p < buf + n; ) {
            const struct inotify_event *ev = (const struct inotify_event *)p;
            bool overflow = (ev->mask & IN_Q_OVERFLOW) != 0;
            for (size_t i = 0; i < active_sheet_count; i++) {
                struct ui_sheet_item *it = &active_sheets[i];
                if (!it->path || !it->base) continue;
                bool match = overflow;
                if (!match && ev->len && strcmp(ev->name, it->base) == 0) {
                    for (size_t w = 0; w < sheet_watch_count; w++) {
                        if (sheet_watches[w].wd == ev->wd &&
                                sheet_watches[w].dir && it->dir &&
                                strcmp(sheet_watches[w].dir, it->dir) == 0) {
                            match = true;
                            break;
                        }
                    }
                }
                if (!match) continue;
                size_t new_len = 0;
                char *new_css = read_sheet_file(it->path, &new_len);
                if (!new_css) continue;
                if (!it->css || it->len != new_len || memcmp(it->css, new_css, new_len) != 0) {
                    free(it->css);
                    it->css = new_css;
                    it->len = new_len;
                    any_changed = true;
                } else {
                    free(new_css);
                }
            }
            p += sizeof(*ev) + ev->len;
        }
    }
    if (any_changed && ui_server) {
        sheet_reload_version++;
        recompute_sheet_hash();
        invalidate_dom_plan_cache();
        struct css_sheet_desc descs[UI_MAX_SHEETS + 4];
        size_t dcount = assemble_sheet_descs(descs, UI_MAX_SHEETS + 4, active_theme_dark);
        ui_dom_reload_sheets(ui_server, descs, dcount, active_sheet_hash,
            active_theme_dark, active_reduced_motion);
    }
    return 0;
}

static void sheet_watches_sync(void) {
    bool need = false;
    for (size_t i = 0; i < active_sheet_count; i++) {
        if (active_sheets[i].dir) { need = true; break; }
    }
    if (!need || !ui_server || !ui_server->display) {
        sheet_watches_close();
        return;
    }
    if (sheet_inotify_fd < 0) {
        sheet_inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (sheet_inotify_fd < 0) return;
        sheet_inotify_source = wl_event_loop_add_fd(
            wl_display_get_event_loop(ui_server->display), sheet_inotify_fd,
            WL_EVENT_READABLE, sheet_inotify_callback, NULL);
        if (!sheet_inotify_source) {
            close(sheet_inotify_fd);
            sheet_inotify_fd = -1;
            return;
        }
    }
    for (size_t i = 0; i < sheet_watch_count; i++) {
        if (sheet_watches[i].wd >= 0) inotify_rm_watch(sheet_inotify_fd, sheet_watches[i].wd);
        free(sheet_watches[i].dir);
        sheet_watches[i].dir = NULL;
        sheet_watches[i].wd = -1;
    }
    sheet_watch_count = 0;
    for (size_t i = 0; i < active_sheet_count && sheet_watch_count < UI_MAX_SHEET_WATCHES; i++) {
        const char *dir = active_sheets[i].dir;
        if (!dir) continue;
        bool seen = false;
        for (size_t j = 0; j < sheet_watch_count; j++)
            if (strcmp(sheet_watches[j].dir, dir) == 0) { seen = true; break; }
        if (seen) continue;
        int wd = inotify_add_watch(sheet_inotify_fd, dir,
            IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE | IN_MODIFY | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF);
        if (wd >= 0) {
            sheet_watches[sheet_watch_count].wd = wd;
            sheet_watches[sheet_watch_count].dir = strdup(dir);
            sheet_watch_count++;
        }
    }
}

static void active_sheets_clear(void) {
    for (size_t i = 0; i < active_sheet_count; i++) {
        free(active_sheets[i].owner);
        free(active_sheets[i].name);
        free(active_sheets[i].layer);
        free(active_sheets[i].path);
        free(active_sheets[i].dir);
        free(active_sheets[i].base);
        free(active_sheets[i].css);
    }
    memset(active_sheets, 0, sizeof(active_sheets));
    active_sheet_count = 0;
}

void ui_layout_finish(void) {
    sheet_watches_close();
    active_sheets_clear();
}

static void *arena_alloc(size_t size) {
    size = (size + 15u) & ~(size_t)15u;
    if (!ui_arena || ui_arena->size - ui_arena->used < size) {
        size_t block = size > UI_ARENA_BLOCK ? size : UI_ARENA_BLOCK;
        struct ui_arena_block *entry = malloc(sizeof(*entry) + block);
        if (!entry) pv_error("Cannot allocate shell layout memory.");
        entry->next = ui_arena;
        entry->used = 0;
        entry->size = block;
        ui_arena = entry;
    }
    void *result = ui_arena->data + ui_arena->used;
    ui_arena->used += size;
    return result;
}

static void arena_reset(void) {
    while (ui_arena) {
        struct ui_arena_block *next = ui_arena->next;
        free(ui_arena);
        ui_arena = next;
    }
}

static char *arena_duplicate(const char *text) {
    if (!text) return NULL;
    size_t length = strlen(text);
    char *copy = arena_alloc(length + 1);
    memcpy(copy, text, length + 1);
    return copy;
}

static char *arena_lower(const char *text) {
    char *copy = arena_duplicate(text);
    if (copy)
        for (char *cursor = copy; *cursor; cursor++)
            if (*cursor >= 'A' && *cursor <= 'Z') *cursor = (char)(*cursor - 'A' + 'a');
    return copy;
}

static pv plist_get(pv plist, const char *name) {
    pv tail = plist;
    while (pv_consp(tail)) {
        pv rest = pv_cdr(tail);
        if (!pv_consp(rest)) return pv_nil();
        if (pv_eq_keyword(pv_car(tail), name)) return pv_car(rest);
        tail = pv_cdr(rest);
    }
    return pv_nil();
}

static size_t list_length(pv list) {
    size_t count = 0;
    while (pv_consp(list)) { count++; list = pv_cdr(list); }
    return count;
}

static void check_list(pv value, size_t limit, const char *description) {
    pv tail = value;
    size_t count = 0;
    while (pv_consp(tail)) {
        if (++count > limit) pv_error("%s exceeds its list budget.", description);
        tail = pv_cdr(tail);
    }
    if (!pv_nilp(tail)) pv_error("%s must be a proper list.", description);
}

static const char *text_value(pv value) {
    if (pv_nilp(value)) return NULL;
    return pv_get_string(value, NULL);
}

static bool keyword_is(pv value, const char *name) {
    return pv_eq_keyword(value, name);
}

static bool kind_is(pv tree, const char *name) {
    return keyword_is(plist_get(tree, "KIND"), name);
}

static double prop_double(pv tree, const char *name, double fallback) {
    pv value = plist_get(tree, name);
    return pv_nilp(value) ? fallback : pv_get_double(value);
}

static double round_value(double number) {
    if (number < 0) return -floor(-number + 0.5);
    return floor(number + 0.5);
}

static pv node_color(pv tree, const char *name) {
    pv value = plist_get(tree, name);
    if (!pv_nilp(value)) return value;
    if (!strcmp(name, "TRACK")) return pv_uint(UINT32_C(0x313244ff));
    if (!strcmp(name, "COLOR")) {
        if (kind_is(tree, "SEPARATOR")) return pv_uint(UINT32_C(0x45475aff));
        if (kind_is(tree, "PROGRESS") || kind_is(tree, "CIRCULAR-PROGRESS"))
            return pv_uint(UINT32_C(0x89b4faff));
    }
    return pv_nil();
}

static void padding_values(pv tree, double out[4]) {
    pv value = plist_get(tree, "PADDING");
    out[0] = out[1] = out[2] = out[3] = 0;
    if (pv_nilp(value)) return;
    int index = 0;
    while (pv_consp(value) && index < 4) {
        out[index++] = pv_get_double(pv_car(value));
        value = pv_cdr(value);
    }
}

static void text_style(pv tree, double scale, uint32_t color, double size,
        double *physical, double *line_height, uint32_t *rgba) {
    pv logical_value = plist_get(tree, "SIZE");
    double logical = pv_nilp(logical_value) ? size : pv_get_double(logical_value);
    pv height_value = plist_get(tree, "LINE-HEIGHT");
    double height = pv_nilp(height_value) ? logical * 1.3 : pv_get_double(height_value);
    *physical = logical * scale;
    *line_height = ceil(height * scale);
    pv color_value = plist_get(tree, "COLOR");
    *rgba = pv_nilp(color_value) ? color : (uint32_t)pv_get_uint(color_value);
}

static void print_error_value(const char *format, pv value) {
    char buffer[512];
    pv_print(value, true, buffer, sizeof(buffer));
    pv_error(format, buffer);
}

struct ui_source {
    const char *owner;
    uint64_t source_id;
    const char *directory;
    bool loader;
};

struct ui_lnode {
    pv tree;
    double width, height;
    uint64_t asset_id;
    bool asset_available;
    int index;
    size_t child_count;
    struct ui_lnode **children;
    struct css_doc *sub_doc;
    struct ui_dom_embed *sub_embeds;
    size_t sub_embed_count;
    double sub_scale;
};

static const char *asset_path(const struct ui_source *source, pv tree, bool icon) {
    const char *raw = text_value(plist_get(tree, icon ? "PATH" : "SRC"));
    if (!raw || !*raw) return "";
    if (raw[0] == '/') return raw;
    if (!source->loader || !source->directory || !source->directory[0] ||
            source->directory[0] != '/')
        pv_error("Relative shell asset paths require a declaring source.");
    size_t length = strlen(source->directory) + strlen(raw) + 1;
    char *joined = arena_alloc(length);
    snprintf(joined, length, "%s%s", source->directory, raw);
    return joined;
}

static const char *backdrop_name(const char *fit, int width, int height) {
    char buffer[96];
    snprintf(buffer, sizeof(buffer), "%dx%d:%s", width, height, fit ? fit : "cover");
    return arena_duplicate(buffer);
}

static void asset_measure(const struct ui_source *source, pv tree, int kind,
        uint64_t *id, uint64_t *packed) {
    if (!ui_server || !source->loader) pv_error("A visible UI asset requires an asset loader.");
    pv name_value = plist_get(tree, "NAME");
    const char *name = NULL;
    const char *path = "";
    if (kind == 2) {
        name = text_value(name_value);
        path = asset_path(source, tree, true);
    } else if (kind == 3) {
        const char *fit = text_value(plist_get(tree, "FIT"));
        path = asset_path(source, tree, false);
        name = backdrop_name(fit ? arena_lower(fit) : NULL,
            (int)pv_get_double(plist_get(tree, "WIDTH")),
            (int)pv_get_double(plist_get(tree, "HEIGHT")));
    } else if (kind == 4 && plist_get(tree, "GLSL") && !pv_nilp(plist_get(tree, "GLSL"))) {
        path = text_value(plist_get(tree, "SRC"));
        name = "glsl";
    } else if (kind == 4) {
        path = asset_path(source, tree, false);
        name = "";
    } else {
        path = asset_path(source, tree, false);
    }
    pv match = pv_nilp(name_value) ? plist_get(tree, "SRC") : name_value;
    *id = tomoe_ui_asset_load(ui_server, source->owner, source->source_id, kind,
        path ? path : "", name ? name : "");
    if (!*id) print_error_value("UI asset loader returned an invalid asset identity: %s.", match);
    *packed = tomoe_ui_asset_size(ui_server, *id);
    if (*packed == UINT64_MAX) pv_error("Shell asset lost during preparation.");
    uint64_t width = *packed >> 32, height = *packed & UINT32_MAX;
    if (*packed && (!width || !height))
        print_error_value("UI asset loader returned invalid packed dimensions: %s.", match);
}


static bool is_el_tree(pv tree) {
    return pv_consp(tree) && pv_eq_keyword(pv_car(tree), "EL") && pv_consp(pv_cdr(tree));
}

struct ui_sub_cleanup {
    struct css_doc *doc;
    struct ui_dom_embed *embeds;
    size_t embed_count;
};

static struct ui_sub_cleanup sub_cleanups[128];
static size_t sub_cleanup_count;
static double cur_resolve_ow = 1920.0, cur_resolve_oh = 1080.0;

static void sub_cleanups_reset(void) {
    for (size_t i = 0; i < sub_cleanup_count; i++) {
        css_doc_destroy(sub_cleanups[i].doc);
        struct ui_dom_embed *em = sub_cleanups[i].embeds;
        for (size_t j = 0; j < sub_cleanups[i].embed_count; j++) {
            for (size_t k = 0; k < em[j].op_count; k++) {
                free(em[j].ops[k].points);
                free(em[j].ops[k].text);
                free(em[j].ops[k].font);
            }
            free(em[j].ops);
            for (size_t k = 0; k < em[j].hit_count; k++) {
                free(em[j].hits[k].key);
                free(em[j].hits[k].command);
                free(em[j].hits[k].hover);
            }
            free(em[j].hits);
        }
        free(em);
    }
    sub_cleanup_count = 0;
}

static void sub_measure_text_cb(void *ctx, const char *text, const char *font,
        double size, double line_height, double *width_out, double *height_out) {
    const double *sp = ctx;
    double scale = (sp && *sp > 0.0) ? *sp : 1.0;
    double psize = size * scale;
    double plh = ceil(line_height * scale);
    if (!(psize > 0.0)) psize = 1.0;
    if (!(plh >= 1.0)) plh = 1.0;
    uint64_t packed = tomoe_ui_text_size(text ? text : "", font && *font ? font : "sans",
        psize, plh, 0);
    if (packed == UINT64_MAX) {
        *width_out = text ? (double)strlen(text) * size * 0.6 : 0.0;
        *height_out = line_height > 0.0 ? line_height : size * 1.2;
        return;
    }
    *width_out = (double)(packed >> 32) / scale;
    *height_out = (double)(packed & UINT32_MAX) / scale;
}

struct ui_embed_vec {
    struct ui_dom_embed *items;
    size_t count, cap;
};

static size_t embed_vec_push(struct ui_embed_vec *v, struct ui_dom_embed item) {
    if (v->count == v->cap) {
        size_t ncap = v->cap ? v->cap * 2 : 8;
        struct ui_dom_embed *ni = realloc(v->items, ncap * sizeof(*ni));
        if (!ni) pv_error("Cannot allocate embedded DOM items.");
        v->items = ni;
        v->cap = ncap;
    }
    v->items[v->count] = item;
    return v->count++;
}

static void build_el_tree(pv tree, const struct ui_source *source, double scale,
        uint32_t color, double fsize, struct ui_embed_vec *embeds,
        uint64_t *asset_ids, size_t *asset_count, size_t asset_limit,
        struct css_input_node *out, int depth);

static void fixup_embed_ptrs(struct css_input_node *node, struct ui_dom_embed *base) {
    if (node->userdata) {
        size_t idx = (size_t)(uintptr_t)node->userdata - 1;
        node->userdata = &base[idx];
    }
    struct css_input_node *kids = (struct css_input_node *)node->children;
    for (size_t i = 0; i < node->child_count; i++)
        fixup_embed_ptrs(&kids[i], base);
}

static void sync_stylesheets(pv sheets_pv, bool dark, bool reduced_motion) {
    bool same_env = (active_theme_dark == dark && active_reduced_motion == reduced_motion);
    if (pv_nilp(sheets_pv) && active_sheet_count == 0 && same_env) return;
    active_sheets_clear();
    active_theme_dark = dark;
    active_reduced_motion = reduced_motion;
    for (pv t = sheets_pv; pv_consp(t) && active_sheet_count < UI_MAX_SHEETS; t = pv_cdr(t)) {
        pv entry = pv_car(t);
        const char *owner = text_value(plist_get(entry, "OWNER"));
        const char *dir = text_value(plist_get(entry, "DIRECTORY"));
        pv name_v = plist_get(entry, "NAME");
        const char *name = pv_keywordp(name_v) ? pv_symbol_name(name_v) : text_value(name_v);
        pv layer_v = plist_get(entry, "LAYER");
        enum css_origin origin = keyword_is(layer_v, "THEME") ? CSS_ORIGIN_THEME : CSS_ORIGIN_AUTHOR;
        const char *layer_str = (origin == CSS_ORIGIN_AUTHOR && !pv_nilp(layer_v)) ? text_value(layer_v) : NULL;
        pv css_v = plist_get(entry, "CSS");
        pv path_v = plist_get(entry, "PATH");
        struct ui_sheet_item *it = &active_sheets[active_sheet_count];
        it->owner = strdup(owner ? owner : "");
        it->name = strdup(name ? name : "");
        it->layer = layer_str ? strdup(layer_str) : NULL;
        it->origin = origin;
        if (!pv_nilp(css_v)) {
            size_t len = 0;
            const char *txt = pv_get_string(css_v, &len);
            it->css = malloc(len + 1);
            if (it->css) { memcpy(it->css, txt, len); it->css[len] = '\0'; it->len = len; }
        } else if (!pv_nilp(path_v)) {
            const char *raw = text_value(path_v);
            char *resolved = NULL;
            if (raw && raw[0] == '/') {
                resolved = strdup(raw);
            } else if (raw && dir && dir[0] == '/') {
                size_t dlen = strlen(dir), rlen = strlen(raw);
                size_t sep = (dlen > 0 && dir[dlen - 1] == '/') ? 0 : 1;
                resolved = malloc(dlen + sep + rlen + 1);
                if (resolved) {
                    memcpy(resolved, dir, dlen);
                    if (sep) resolved[dlen] = '/';
                    memcpy(resolved + dlen + sep, raw, rlen + 1);
                }
            }
            if (resolved) {
                it->path = resolved;
                const char *slash = strrchr(resolved, '/');
                if (slash && slash > resolved) {
                    it->dir = strndup(resolved, (size_t)(slash - resolved));
                    it->base = strdup(slash + 1);
                } else if (slash == resolved) {
                    it->dir = strdup("/");
                    it->base = strdup(slash + 1);
                }
                it->css = read_sheet_file(resolved, &it->len);
            }
        }
        active_sheet_count++;
    }
    recompute_sheet_hash();
    sheet_watches_sync();
}
static void sub_font_metrics_cb(void *ctx, const char *text, const char *font,
        double size, double line_height, struct css_font_metrics *out) {
    const double *sp = ctx;
    tomoe_ui_font_metrics(text, font, size, line_height, (sp && *sp > 0.0) ? *sp : 1.0, out);
}

static void measure_node(struct ui_lnode *node, const struct ui_source *source,
        double scale, uint32_t color, double size);

static struct ui_lnode *new_child(struct ui_lnode *parent, pv tree,
        const struct ui_source *source, double scale, uint32_t color, double size) {
    struct ui_lnode *child = arena_alloc(sizeof(*child));
    memset(child, 0, sizeof(*child));
    child->tree = tree;
    measure_node(child, source, scale, color, size);
    parent->children[parent->child_count++] = child;
    return child;
}

static void measure_node(struct ui_lnode *node, const struct ui_source *source,
        double scale, uint32_t color, double size) {
    pv tree = node->tree;
    if (is_el_tree(tree)) {
        node->sub_scale = scale;
        struct css_doc *doc = css_doc_create(sub_measure_text_cb, &node->sub_scale);
        if (!doc) pv_error("Cannot allocate nested CSS document.");
        css_doc_set_font_metrics(doc, sub_font_metrics_cb);
        struct css_media media = {
            .width = cur_resolve_ow / scale, .height = cur_resolve_oh / scale,
            .scale = scale, .dark = active_theme_dark, .reduced_motion = active_reduced_motion
        };
        css_doc_set_media(doc, &media);
        struct css_sheet_desc descs[UI_MAX_SHEETS + 4];
        size_t dcount = assemble_sheet_descs(descs, UI_MAX_SHEETS + 4, active_theme_dark);
        css_doc_set_sheets(doc, descs, dcount);
        struct ui_embed_vec embeds = { 0 };
        uint64_t dummy_assets[64];
        size_t dummy_count = 0;
        struct css_input_node root_in;
        build_el_tree(tree, source, scale, color, size, &embeds, dummy_assets, &dummy_count, 64, &root_in, 0);
        if (embeds.count > 0) fixup_embed_ptrs(&root_in, embeds.items);
        css_doc_reconcile(doc, &root_in, layout_monotonic_seconds());
        css_doc_layout_ex(doc, cur_resolve_ow / scale, cur_resolve_oh / scale, false, false);
        struct css_box outer;
        css_doc_root_outer_box(doc, &outer);
        node->width = ceil(outer.width * scale);
        node->height = ceil(outer.height * scale);
        node->sub_doc = doc;
        node->sub_embeds = embeds.items;
        node->sub_embed_count = embeds.count;
        if (sub_cleanup_count < sizeof(sub_cleanups) / sizeof(sub_cleanups[0])) {
            sub_cleanups[sub_cleanup_count++] = (struct ui_sub_cleanup){
                doc, embeds.items, embeds.count
            };
        }
        return;
    }
    pv children = plist_get(tree, "CHILDREN");
    node->child_count = 0;
    node->children = NULL;
    size_t count = list_length(children);
    if (count) node->children = arena_alloc(count * sizeof(*node->children));
    for (pv tail = children; pv_consp(tail); tail = pv_cdr(tail))
        new_child(node, pv_car(tail), source, scale, color, size);
    double width = 0, height = 0;
    if (kind_is(tree, "ROW") || kind_is(tree, "COLUMN") || kind_is(tree, "BUTTON")) {
        bool horizontal = !kind_is(tree, "COLUMN");
        double padding[4];
        padding_values(tree, padding);
        double gap = prop_double(tree, "GAP", kind_is(tree, "BUTTON") ? 4 : 0);
        double main = scale * gap * (double)(node->child_count ? node->child_count - 1 : 0);
        for (size_t i = 0; i < node->child_count; i++)
            main += horizontal ? node->children[i]->width : node->children[i]->height;
        double cross = 0;
        bool any = false;
        for (size_t i = 0; i < node->child_count; i++) {
            double value = horizontal ? node->children[i]->height : node->children[i]->width;
            if (!any || value > cross) { cross = value; any = true; }
        }
        if (!any) cross = 0;
        width = (horizontal ? main : cross) + scale * (padding[1] + padding[3]);
        height = (horizontal ? cross : main) + scale * (padding[0] + padding[2]);
    } else if (kind_is(tree, "STACK")) {
        for (size_t i = 0; i < node->child_count; i++) {
            if (node->children[i]->width > width) width = node->children[i]->width;
            if (node->children[i]->height > height) height = node->children[i]->height;
        }
    } else if (kind_is(tree, "TEXT")) {
        double physical, line_height;
        uint32_t rgba;
        text_style(tree, scale, color, size, &physical, &line_height, &rgba);
        uint64_t packed;
        if (physical > 0) {
            const char *text = text_value(plist_get(tree, "TEXT"));
            const char *font = text_value(plist_get(tree, "FONT"));
            packed = tomoe_ui_text_size(text ? text : "", font ? font : "sans",
                physical, line_height > 1 ? line_height : 1,
                !pv_nilp(plist_get(tree, "MARKUP")));
            if (packed == UINT64_MAX) pv_error("Cannot measure UI text.");
        } else {
            double ceiling = ceil(line_height);
            packed = ceiling > 0 ? (uint64_t)ceiling : 0;
        }
        width = (double)(packed >> 32);
        height = line_height == 0 ? 0 : (double)(packed & UINT32_MAX);
        pv rotate = plist_get(tree, "ROTATE");
        if (!pv_nilp(rotate)) {
            int64_t degrees = pv_get_int(rotate);
            if (degrees == 90 || degrees == 270) {
                double swap = width;
                width = height;
                height = swap;
            }
        }
    } else if (kind_is(tree, "SEPARATOR")) {
        pv orientation = plist_get(tree, "ORIENTATION");
        double thickness = prop_double(tree, "THICKNESS", 1);
        if (pv_nilp(orientation) || keyword_is(orientation, "HORIZONTAL"))
            height = scale * thickness;
        else
            width = scale * thickness;
    } else if (kind_is(tree, "CIRCULAR-PROGRESS")) {
        width = scale * prop_double(tree, "SIZE", 16);
        height = width;
    } else if (kind_is(tree, "IMAGE") || kind_is(tree, "ICON")) {
        bool icon = kind_is(tree, "ICON");
        uint64_t id, packed;
        asset_measure(source, tree, icon ? 2 : 1, &id, &packed);
        node->asset_id = id;
        node->asset_available = packed > 0;
        if (icon) {
            double icon_size = prop_double(tree, "SIZE", 16);
            width = ceil(scale * icon_size);
            height = width;
        } else {
            width = (double)(packed >> 32);
            height = (double)(packed & UINT32_MAX);
        }
    }
    pv override = plist_get(tree, "WIDTH");
    if (!pv_nilp(override)) width = scale * pv_get_double(override);
    override = plist_get(tree, "HEIGHT");
    if (!pv_nilp(override)) height = scale * pv_get_double(override);
    node->width = width;
    node->height = height;
}

struct ui_irect { int x, y, width, height; };
struct ui_rect { double x, y, width, height; };

enum ui_draw_kind { UI_DRAW_SHAPE, UI_DRAW_TEXT, UI_DRAW_ASSET, UI_DRAW_ARC };

struct ui_draw {
    int kind;
    int clip[4];
    double x, y, width, height, radius, stroke, start, end;
    uint32_t rgba;
    int rotate, tint, markup;
    uint64_t asset;
    char *text, *font;
    int fill, stop_count, shadow_count;
    double geometry[4], stop_at[UI_SHAPE_STOPS];
    uint32_t stop_rgba[UI_SHAPE_STOPS];
    double shadow[UI_SHAPE_SHADOWS][4];
    uint32_t shadow_rgba[UI_SHAPE_SHADOWS];
    uint8_t shadow_inset[UI_SHAPE_SHADOWS];
    double *points;
    long point_count;
};

struct ui_plan_hit {
    char *key, *command, *hover;
    int x, y, width, height;
};

struct ui_builder {
    struct ui_draw *draw;
    size_t draw_count, draw_capacity;
    struct ui_plan_hit *hits;
    size_t hit_count, hit_capacity;
    double scale;
    uint32_t color;
    double size;
};

static struct ui_draw *push_draw(struct ui_builder *builder) {
    if (builder->draw_count == builder->draw_capacity) {
        size_t capacity = builder->draw_capacity ? builder->draw_capacity * 2 : 32;
        struct ui_draw *draw = realloc(builder->draw, capacity * sizeof(*draw));
        if (!draw) pv_error("Cannot allocate shell draw plan.");
        builder->draw = draw;
        builder->draw_capacity = capacity;
    }
    struct ui_draw *entry = &builder->draw[builder->draw_count++];
    memset(entry, 0, sizeof(*entry));
    return entry;
}

static struct ui_plan_hit *push_hit(struct ui_builder *builder) {
    if (builder->hit_count == builder->hit_capacity) {
        size_t capacity = builder->hit_capacity ? builder->hit_capacity * 2 : 8;
        struct ui_plan_hit *hits = realloc(builder->hits, capacity * sizeof(*hits));
        if (!hits) pv_error("Cannot allocate shell hit plan.");
        builder->hits = hits;
        builder->hit_capacity = capacity;
    }
    struct ui_plan_hit *entry = &builder->hits[builder->hit_count++];
    memset(entry, 0, sizeof(*entry));
    return entry;
}

static char *copy_text(const char *text) {
    if (!text) return NULL;
    size_t length = strlen(text);
    char *copy = malloc(length + 1);
    if (!copy) pv_error("Cannot allocate shell draw plan.");
    memcpy(copy, text, length + 1);
    return copy;
}

static void set_clip(struct ui_draw *draw, const struct ui_irect *clip) {
    draw->clip[0] = clip->x;
    draw->clip[1] = clip->y;
    draw->clip[2] = clip->width;
    draw->clip[3] = clip->height;
}

static struct ui_irect rounded_rect(struct ui_rect rect) {
    int left = (int)round_value(rect.x), top = (int)round_value(rect.y);
    struct ui_irect result;
    result.x = left;
    result.y = top;
    result.width = (int)round_value(rect.x + rect.width) - left;
    result.height = (int)round_value(rect.y + rect.height) - top;
    if (result.width < 0) result.width = 0;
    if (result.height < 0) result.height = 0;
    return result;
}

static struct ui_irect intersect(struct ui_irect a, struct ui_irect b) {
    struct ui_irect result;
    result.x = a.x > b.x ? a.x : b.x;
    result.y = a.y > b.y ? a.y : b.y;
    int right = a.x + a.width < b.x + b.width ? a.x + a.width : b.x + b.width;
    int bottom = a.y + a.height < b.y + b.height ? a.y + a.height : b.y + b.height;
    result.width = right - result.x;
    result.height = bottom - result.y;
    if (result.width < 0) result.width = 0;
    if (result.height < 0) result.height = 0;
    return result;
}

static bool fill_gradient(struct ui_draw *op, pv background) {
    bool linear = keyword_is(pv_car(background), "LINEAR");
    op->fill = linear ? UI_FILL_LINEAR : UI_FILL_RADIAL;
    pv scan = pv_cdr(background);
    for (int i = 0; i < (linear ? 1 : 4); i++) {
        if (!pv_consp(scan)) return false;
        op->geometry[i] = linear && i == 0 ? pv_get_double(pv_car(scan)) * ui_pi / 180.0
                                          : pv_get_double(pv_car(scan));
        scan = pv_cdr(scan);
    }
    while (pv_consp(scan)) {
        if (op->stop_count >= UI_SHAPE_STOPS) return false;
        op->stop_at[op->stop_count] = pv_get_double(pv_car(scan));
        scan = pv_cdr(scan);
        if (!pv_consp(scan)) return false;
        op->stop_rgba[op->stop_count] = (uint32_t)pv_get_uint(pv_car(scan));
        op->stop_count++;
        scan = pv_cdr(scan);
    }
    return true;
}

static void fill_shadows(struct ui_draw *op, pv shadow, double scale) {
    for (pv entry = shadow; pv_consp(entry); entry = pv_cdr(entry)) {
        if (op->shadow_count >= UI_SHAPE_SHADOWS) break;
        pv field = pv_car(entry);
        bool inset = false;
        if (pv_consp(field) && keyword_is(pv_car(field), "INSET")) {
            inset = true;
            field = pv_cdr(field);
        }
        double *box = op->shadow[op->shadow_count];
        int count = 0;
        for (; count < 4 && pv_consp(field); count++) {
            box[count] = scale * pv_get_double(pv_car(field));
            field = pv_cdr(field);
        }
        if (count < 4 || !pv_consp(field)) break;
        op->shadow_rgba[op->shadow_count] = (uint32_t)pv_get_uint(pv_car(field));
        field = pv_cdr(field);
        if (pv_consp(field)) {
            pv mode = pv_car(field);
            if (keyword_is(mode, "INSET") || (!pv_nilp(mode) && !pv_keywordp(mode)))
                inset = true;
        }
        op->shadow_inset[op->shadow_count] = inset ? 1 : 0;
        op->shadow_count++;
    }
}

static struct ui_draw *fill_shape(struct ui_builder *builder, double x, double y,
        double width, double height, pv background, pv shadow,
        double radius, double stroke, const struct ui_irect *clip, bool shapes) {
    if (pv_nilp(background) && pv_nilp(shadow)) return NULL;
    struct ui_draw *op = push_draw(builder);
    op->kind = UI_DRAW_SHAPE;
    op->x = x;
    op->y = y;
    op->width = width;
    op->height = height;
    op->radius = radius;
    op->stroke = stroke;
    if (pv_consp(background)) {
        if (!fill_gradient(op, background)) {
            builder->draw_count--;
            return NULL;
        }
        if (op->stop_count < 2) {
            builder->draw_count--;
            return NULL;
        }
    } else if (!pv_nilp(background)) {
        op->rgba = (uint32_t)pv_get_uint(background);
    }
    if (pv_consp(shadow)) fill_shadows(op, shadow, builder->scale);
    if (!(op->rgba & 0xff) && op->stop_count == 0 && op->shadow_count == 0) {
        builder->draw_count--;
        return NULL;
    }
    (void)shapes;
    set_clip(op, clip);
    return op;
}

static struct ui_draw *fill_rect(struct ui_builder *builder, struct ui_irect box,
        pv color, pv shadow, double radius, double stroke,
        const struct ui_irect *clip) {
    if (pv_nilp(color) && pv_nilp(shadow)) return NULL;
    return fill_shape(builder, box.x, box.y, box.width, box.height, color, shadow,
        radius, stroke, clip, false);
}

static void place_shape(struct ui_builder *builder, struct ui_lnode *node,
        struct ui_rect rect, struct ui_irect clip) {
    pv points = plist_get(node->tree, "POINTS");
    long count = 0;
    for (pv scan = points; pv_consp(scan); scan = pv_cdr(scan)) count++;
    if (count < 6 || count % 2 || count > 2 * UI_SHAPE_POINTS) return;
    struct ui_draw *op = fill_shape(builder, rect.x, rect.y, rect.width, rect.height,
        plist_get(node->tree, "BACKGROUND"), plist_get(node->tree, "SHADOW"),
        0, 0, &clip, true);
    if (!op) return;
    op->points = malloc((size_t)count * sizeof(double));
    if (!op->points) {
        builder->draw_count--;
        return;
    }
    long index = 0;
    for (pv scan = points; pv_consp(scan) && index < count; scan = pv_cdr(scan))
        op->points[index++] = builder->scale * pv_get_double(pv_car(scan));
    op->point_count = count;
}

static void place_node(struct ui_builder *builder, struct ui_lnode *node,
        struct ui_rect rect, struct ui_irect inherited);

static void place_children(struct ui_builder *builder, struct ui_lnode *node,
        struct ui_rect rect, struct ui_irect clip);

static void place_flex(struct ui_builder *builder, struct ui_lnode *node,
        struct ui_rect rect, struct ui_irect clip, bool horizontal) {
    pv tree = node->tree;
    double padding[4];
    padding_values(tree, padding);
    double x = rect.x + builder->scale * padding[3];
    double y = rect.y + builder->scale * padding[0];
    double width = rect.width - builder->scale * (padding[1] + padding[3]);
    double height = rect.height - builder->scale * (padding[0] + padding[2]);
    if (width < 0) width = 0;
    if (height < 0) height = 0;
    double inner_main = horizontal ? width : height;
    double inner_cross = horizontal ? height : width;
    double gap = builder->scale * prop_double(tree, "GAP", kind_is(tree, "BUTTON") ? 4 : 0);
    double grow = 0;
    for (size_t i = 0; i < node->child_count; i++)
        grow += prop_double(node->children[i]->tree, "GROW",
            kind_is(node->children[i]->tree, "SPACER") ? 1 : 0);
    double occupied = gap * (double)(node->child_count ? node->child_count - 1 : 0);
    for (size_t i = 0; i < node->child_count; i++)
        occupied += horizontal ? node->children[i]->width : node->children[i]->height;
    double leftover = inner_main - occupied;
    if (leftover < 0) leftover = 0;
    pv justify = plist_get(tree, "JUSTIFY");
    double offset = 0;
    if (!(grow > 0)) {
        if (keyword_is(justify, "CENTER")) offset = leftover / 2;
        else if (keyword_is(justify, "END")) offset = leftover;
    }
    double cursor = (horizontal ? x : y) + offset;
    struct ui_rect content = { x, y, width, height };
    struct ui_irect content_clip = intersect(clip, rounded_rect(content));
    pv align = plist_get(tree, "ALIGN");
    bool align_center = pv_nilp(align) ?
        (kind_is(tree, "ROW") || kind_is(tree, "BUTTON")) : keyword_is(align, "CENTER");
    bool align_stretch = keyword_is(align, "STRETCH");
    bool align_end = keyword_is(align, "END");
    for (size_t i = 0; i < node->child_count; i++) {
        struct ui_lnode *child = node->children[i];
        double child_grow = prop_double(child->tree, "GROW",
            kind_is(child->tree, "SPACER") ? 1 : 0);
        double main = (horizontal ? child->width : child->height) +
            (grow > 0 ? leftover * (child_grow / grow) : 0);
        double cross = (kind_is(child->tree, "SEPARATOR") || align_stretch) ? inner_cross :
            (inner_cross < (horizontal ? child->height : child->width) ?
             inner_cross : (horizontal ? child->height : child->width));
        double cross_position = (horizontal ? y : x);
        if (align_center) cross_position += (inner_cross - cross) / 2;
        else if (align_end) cross_position += inner_cross - cross;
        struct ui_rect box = horizontal ?
            (struct ui_rect){ cursor, cross_position, main, cross } :
            (struct ui_rect){ cross_position, cursor, cross, main };
        place_node(builder, child, box, content_clip);
        cursor += main + gap;
    }
}

static const char *hit_key(struct ui_lnode *node, struct ui_builder *builder) {
    pv key = plist_get(node->tree, "KEY");
    if (!pv_nilp(key)) return arena_lower(pv_symbol_name(key));
    char buffer[32];
    snprintf(buffer, sizeof(buffer), "node-%d", node->index);
    return arena_duplicate(buffer);
}

static void add_hit(struct ui_builder *builder, struct ui_lnode *node, struct ui_irect clip) {
    pv click = plist_get(node->tree, "ON-CLICK");
    pv hover = plist_get(node->tree, "ON-HOVER");
    if (pv_nilp(click) && pv_nilp(hover)) return;
    const char *key = hit_key(node, builder);
    for (size_t i = 0; i < builder->hit_count; i++)
        if (!strcmp(builder->hits[i].key, key))
            pv_error("Duplicate shell click key \"%s\" within one surface.", key);
    struct ui_plan_hit *hit = push_hit(builder);
    hit->key = copy_text(key);
    hit->command = copy_text(pv_nilp(click) ? "none" :
        arena_lower(pv_symbol_name(click)));
    hit->hover = pv_nilp(hover) ? NULL : copy_text(arena_lower(pv_symbol_name(hover)));
    hit->x = clip.x;
    hit->y = clip.y;
    hit->width = clip.width;
    hit->height = clip.height;
}

static void push_text(struct ui_builder *builder, int x, int y, const char *text,
        const char *font, double size, double line_height, uint32_t rgba, int rotate,
        int markup, const struct ui_irect *clip) {
    struct ui_draw *op = push_draw(builder);
    op->kind = UI_DRAW_TEXT;
    op->x = x;
    op->y = y;
    op->width = size;
    op->height = line_height;
    op->rgba = rgba;
    op->rotate = rotate;
    op->markup = markup;
    op->text = copy_text(text ? text : "");
    op->font = copy_text(font ? font : "sans");
    set_clip(op, clip);
}

static void place_node(struct ui_builder *builder, struct ui_lnode *node,
        struct ui_rect rect, struct ui_irect inherited) {
    pv tree = node->tree;
    struct ui_irect box = rounded_rect(rect);
    struct ui_irect clip = intersect(box, inherited);
    if (node->sub_doc) {
        double sc = builder->scale;
        css_doc_layout_ex(node->sub_doc, rect.width / sc, rect.height / sc, true, true);
        extern void paint_css_doc_to_builder(struct css_doc *doc, struct ui_builder *builder,
            double ox, double oy, struct ui_irect base_clip);
        paint_css_doc_to_builder(node->sub_doc, builder, rect.x, rect.y, inherited);
        return;
    }
    double radius = builder->scale * prop_double(tree, "RADIUS",
        kind_is(tree, "PROGRESS") ? 2 : 0);
    double border = builder->scale * prop_double(tree, "BORDER", 0);
    if (kind_is(tree, "SHAPE")) {
        if (inherited.width > 0 && inherited.height > 0) {
            add_hit(builder, node, clip);
            place_shape(builder, node, rect, inherited);
        }
        return;
    }
    if (clip.width > 0 && clip.height > 0) {
        add_hit(builder, node, clip);
        pv shadow = plist_get(tree, "SHADOW");
        fill_rect(builder, box, plist_get(tree, "BACKGROUND"), shadow,
                  radius, 0, pv_consp(shadow) ? &inherited : &clip);
        if (border > 0)
            fill_rect(builder, box, plist_get(tree, "BORDER-COLOR"), pv_nil(),
                      radius, border, &clip);
        if (kind_is(tree, "ROW") || kind_is(tree, "COLUMN") || kind_is(tree, "BUTTON"))
            place_flex(builder, node, rect, clip, !kind_is(tree, "COLUMN"));
        else if (kind_is(tree, "STACK"))
            place_children(builder, node, rect, clip);
        else if (kind_is(tree, "TEXT")) {
            double physical, line_height;
            uint32_t rgba;
            text_style(tree, builder->scale, builder->color, builder->size,
                &physical, &line_height, &rgba);
            if (physical > 0 && line_height > 0) {
                pv rotate = plist_get(tree, "ROTATE");
                push_text(builder, box.x, box.y, text_value(plist_get(tree, "TEXT")),
                    text_value(plist_get(tree, "FONT")), physical, line_height, rgba,
                    pv_nilp(rotate) ? 0 : (int)pv_get_int(rotate),
                    !pv_nilp(plist_get(tree, "MARKUP")), &clip);
            }
        } else if (kind_is(tree, "IMAGE")) {
            if (node->asset_available && box.width > 0 && box.height > 0) {
                struct ui_draw *op = push_draw(builder);
                op->kind = UI_DRAW_ASSET;
                op->asset = node->asset_id;
                op->x = box.x;
                op->y = box.y;
                op->width = box.width;
                op->height = box.height;
                op->tint = 0;
                op->rgba = 0;
                set_clip(op, &clip);
            }
        } else if (kind_is(tree, "ICON")) {
            int px = box.width < box.height ? box.width : box.height;
            if (px > 0) {
                if (node->asset_available) {
                    int x = (int)round_value(box.x + (box.width - px) / 2.0);
                    int y = (int)round_value(box.y + (box.height - px) / 2.0);
                    pv color = plist_get(tree, "COLOR");
                    struct ui_draw *op = push_draw(builder);
                    op->kind = UI_DRAW_ASSET;
                    op->asset = node->asset_id;
                    op->x = x;
                    op->y = y;
                    op->width = px;
                    op->height = px;
                    op->tint = !pv_nilp(color);
                    op->rgba = pv_nilp(color) ? 0 : (uint32_t)pv_get_uint(color);
                    set_clip(op, &clip);
                } else {
                    pv color = plist_get(tree, "COLOR");
                    push_text(builder, box.x, box.y, text_value(plist_get(tree, "NAME")), "sans",
                        0.75 * box.height, (double)box.height,
                        pv_nilp(color) ? UINT32_MAX : (uint32_t)pv_get_uint(color), 0, 0,
                        &clip);
                }
            }
        } else if (kind_is(tree, "SEPARATOR"))
            fill_rect(builder, box, node_color(tree, "COLOR"), pv_nil(), 0, 0, &clip);
        else if (kind_is(tree, "PROGRESS")) {
            fill_rect(builder, box, node_color(tree, "TRACK"), pv_nil(), radius, 0, &clip);
            pv value = plist_get(tree, "VALUE");
            double fraction = pv_nilp(value) ? 0 : pv_get_double(value);
            struct ui_irect bar = box;
            bar.width = (int)round_value((double)box.width * fraction);
            fill_rect(builder, bar, node_color(tree, "COLOR"), pv_nil(), radius, 0, &clip);
        } else if (kind_is(tree, "CIRCULAR-PROGRESS")) {
            double thickness = builder->scale * prop_double(tree, "THICKNESS", 2);
            double inner = box.width < box.height ? box.width : box.height;
            double ring = (inner - thickness) / 2;
            if (ring < 0) ring = 0;
            double cx = box.x + box.width / 2.0;
            double cy = box.y + box.height / 2.0;
            long double start = -(ui_pi / 2);
            if (thickness > 0 && ring > 0) {
                pv value = plist_get(tree, "VALUE");
                double fraction = pv_nilp(value) ? 0 : pv_get_double(value);
                struct ui_draw *op = push_draw(builder);
                op->kind = UI_DRAW_ARC;
                op->x = cx;
                op->y = cy;
                op->width = ring;
                op->height = thickness;
                op->start = (double)start;
                op->end = (double)(start + 2 * ui_pi);
                pv track = node_color(tree, "TRACK");
                op->rgba = pv_nilp(track) ? UINT32_MAX : (uint32_t)pv_get_uint(track);
                set_clip(op, &clip);
                if (fraction > 0) {
                    struct ui_draw *arc = push_draw(builder);
                    arc->kind = UI_DRAW_ARC;
                    arc->x = cx;
                    arc->y = cy;
                    arc->width = ring;
                    arc->height = thickness;
                    arc->start = (double)start;
                    arc->end = (double)(start + 2 * ui_pi * (long double)fraction);
                    pv color = node_color(tree, "COLOR");
                    arc->rgba = pv_nilp(color) ? 0 : (uint32_t)pv_get_uint(color);
                    set_clip(arc, &clip);
                }
            }
        }
    }
}

static void place_children(struct ui_builder *builder, struct ui_lnode *node,
        struct ui_rect rect, struct ui_irect clip) {
    for (size_t i = 0; i < node->child_count; i++)
        place_node(builder, node->children[i], rect, clip);
}

static void index_tree(struct ui_lnode *node, int *serial) {
    node->index = ++*serial;
    for (size_t i = 0; i < node->child_count; i++) index_tree(node->children[i], serial);
}

static void collect_asset_ids(struct ui_lnode *node, uint64_t *ids, size_t *count, size_t limit) {
    if ((kind_is(node->tree, "IMAGE") || kind_is(node->tree, "ICON")) && node->asset_id) {
        bool seen = false;
        for (size_t i = 0; i < *count; i++)
            if (ids[i] == node->asset_id) { seen = true; break; }
        if (!seen && *count < limit) ids[(*count)++] = node->asset_id;
    }
    for (size_t i = 0; i < node->child_count; i++)
        collect_asset_ids(node->children[i], ids, count, limit);
}

struct ui_cached_plan {
    bool used;
    uint64_t touched;
    char *identity;
    char *arguments;
    uint64_t id;
    double *measure;
    size_t measure_count;
    struct ui_draw *draw;
    size_t draw_count;
    struct ui_plan_hit *hits;
    size_t hit_count;
    struct ui_dom *dom;
};

static struct ui_cached_plan plan_cache[UI_PLAN_CACHE];
static size_t plan_cache_count;
static uint64_t next_plan_id;
static uint64_t plan_clock;
static uint64_t plan_staged;

static void free_draw(struct ui_draw *draw, size_t count) {
    for (size_t i = 0; i < count; i++) {
        free(draw[i].text);
        free(draw[i].font);
        free(draw[i].points);
    }
    free(draw);
}

static void free_hits(struct ui_plan_hit *hits, size_t count) {
    for (size_t i = 0; i < count; i++) {
        free(hits[i].key);
        free(hits[i].command);
        free(hits[i].hover);
    }
    free(hits);
}

static void forget_plan(struct ui_cached_plan *entry) {
    free(entry->identity);
    free(entry->arguments);
    free(entry->measure);
    free_draw(entry->draw, entry->draw_count);
    free_hits(entry->hits, entry->hit_count);
    ui_dom_unref(entry->dom);
    memset(entry, 0, sizeof(*entry));
    plan_cache_count--;
}

static bool make_plan_room(void) {
    struct ui_cached_plan *oldest = NULL;
    for (size_t i = 0; i < UI_PLAN_CACHE; i++) {
        struct ui_cached_plan *entry = &plan_cache[i];
        if (entry->used && entry->touched <= plan_staged &&
                (!oldest || entry->touched < oldest->touched))
            oldest = entry;
    }
    if (!oldest) return false;
    forget_plan(oldest);
    return true;
}

static void invalidate_dom_plan_cache(void) {
    for (size_t i = 0; i < UI_PLAN_CACHE; i++) {
        if (plan_cache[i].used && plan_cache[i].dom) {
            free(plan_cache[i].arguments);
            plan_cache[i].arguments = strdup("");
        }
    }
}

static void shape_from_draw(struct ui_shape *shape, const struct ui_draw *draw) {
    *shape = (struct ui_shape){
        .x = draw->x, .y = draw->y, .width = draw->width, .height = draw->height,
        .radius = draw->radius, .stroke = draw->stroke, .rgba = draw->rgba, .fill = draw->fill,
        .stop_count = draw->stop_count, .shadow_count = draw->shadow_count,
        .point_count = draw->point_count
    };
    memcpy(shape->geometry, draw->geometry, sizeof(shape->geometry));
    memcpy(shape->stop_at, draw->stop_at, sizeof(shape->stop_at));
    memcpy(shape->stop_rgba, draw->stop_rgba, sizeof(shape->stop_rgba));
    memcpy(shape->shadow, draw->shadow, sizeof(shape->shadow));
    memcpy(shape->shadow_rgba, draw->shadow_rgba, sizeof(shape->shadow_rgba));
    memcpy(shape->shadow_inset, draw->shadow_inset, sizeof(shape->shadow_inset));
}

static void draw_from_shape(struct ui_draw *draw, const struct ui_shape *shape) {
    draw->x = shape->x; draw->y = shape->y;
    draw->width = shape->width; draw->height = shape->height;
    draw->radius = shape->radius; draw->stroke = shape->stroke;
    draw->rgba = shape->rgba; draw->fill = shape->fill;
    draw->stop_count = shape->stop_count; draw->shadow_count = shape->shadow_count;
    memcpy(draw->geometry, shape->geometry, sizeof(draw->geometry));
    memcpy(draw->stop_at, shape->stop_at, sizeof(draw->stop_at));
    memcpy(draw->stop_rgba, shape->stop_rgba, sizeof(draw->stop_rgba));
    memcpy(draw->shadow, shape->shadow, sizeof(draw->shadow));
    memcpy(draw->shadow_rgba, shape->shadow_rgba, sizeof(draw->shadow_rgba));
    memcpy(draw->shadow_inset, shape->shadow_inset, sizeof(draw->shadow_inset));
    draw->points = NULL;
    draw->point_count = 0;
}

struct builder_paint_ctx {
    struct ui_builder *builder;
    double ox, oy;
    struct ui_irect clips[32];
    int clip_depth;
    int hit_serial;
};

static struct ui_irect bp_cur_clip(const struct builder_paint_ctx *ctx) {
    return ctx->clip_depth > 0 ? ctx->clips[ctx->clip_depth - 1] : (struct ui_irect){ 0, 0, 0, 0 };
}

static void bp_shape(void *vctx, const struct css_paint_shape *src) {
    struct builder_paint_ctx *ctx = vctx;
    struct ui_irect clip = bp_cur_clip(ctx);
    if (clip.width <= 0 || clip.height <= 0) return;
    double sc = ctx->builder->scale;
    struct ui_draw *op = push_draw(ctx->builder);
    op->kind = UI_DRAW_SHAPE;
    struct ui_draw *sh = op;
    sh->x = ctx->ox + src->x * sc;
    sh->y = ctx->oy + src->y * sc;
    sh->width = src->width * sc;
    sh->height = src->height * sc;
    sh->radius = fmax(0.0, src->radius * sc);
    sh->stroke = fmax(0.0, src->stroke * sc);
    sh->rgba = src->rgba;
    sh->fill = src->fill;
    memcpy(sh->geometry, src->geometry, sizeof(sh->geometry));
    sh->stop_count = src->stop_count;
    memcpy(sh->stop_at, src->stop_at, sizeof(sh->stop_at));
    memcpy(sh->stop_rgba, src->stop_rgba, sizeof(sh->stop_rgba));
    sh->shadow_count = src->shadow_count;
    for (int i = 0; i < src->shadow_count && i < UI_SHAPE_SHADOWS; i++) {
        sh->shadow[i][0] = src->shadow[i][0] * sc;
        sh->shadow[i][1] = src->shadow[i][1] * sc;
        sh->shadow[i][2] = fmax(0.0, src->shadow[i][2] * sc);
        sh->shadow[i][3] = src->shadow[i][3] * sc;
        sh->shadow_rgba[i] = src->shadow_rgba[i];
        sh->shadow_inset[i] = src->shadow_inset[i];
    }
    set_clip(op, &clip);
}

static void bp_text(void *vctx, double x, double y, const char *text,
        const char *font, double size, double line_height, uint32_t rgba, int rotate) {
    struct builder_paint_ctx *ctx = vctx;
    struct ui_irect clip = bp_cur_clip(ctx);
    if (!text || !text[0] || clip.width <= 0 || clip.height <= 0) return;
    double sc = ctx->builder->scale;
    double psize = size * sc;
    if (!(psize > 0.0)) return;
    double plh = ceil(line_height * sc);
    if (!(plh >= 1.0)) plh = 1.0;
    int r = ((rotate % 360) + 360) % 360;
    r = (r == 90 || r == 180 || r == 270) ? r : 0;
    push_text(ctx->builder, (int)llround(ctx->ox + x * sc), (int)llround(ctx->oy + y * sc),
        text, font && *font ? font : "sans", psize, plh, rgba, r, 0, &clip);
}

static void bp_clip_push(void *vctx, int x, int y, int width, int height) {
    struct builder_paint_ctx *ctx = vctx;
    double sc = ctx->builder->scale;
    struct ui_irect r = {
        (int)floor(ctx->ox + (double)x * sc), (int)floor(ctx->oy + (double)y * sc),
        (int)ceil((double)width * sc), (int)ceil((double)height * sc)
    };
    struct ui_irect clipped = intersect(bp_cur_clip(ctx), r);
    if (ctx->clip_depth < 32) ctx->clips[ctx->clip_depth++] = clipped;
}

static void bp_clip_pop(void *vctx) {
    struct builder_paint_ctx *ctx = vctx;
    if (ctx->clip_depth > 1) ctx->clip_depth--;
}

static void bp_hit(void *vctx, const char *key, const char *on_click,
        const char *on_hover, int x, int y, int width, int height) {
    struct builder_paint_ctx *ctx = vctx;
    double sc = ctx->builder->scale;
    struct ui_irect hr = {
        (int)floor(ctx->ox + (double)x * sc), (int)floor(ctx->oy + (double)y * sc),
        (int)ceil((double)width * sc), (int)ceil((double)height * sc)
    };
    hr = intersect(bp_cur_clip(ctx), hr);
    if (hr.width <= 0 || hr.height <= 0) return;
    char kbuf[64];
    const char *use_key = (key && key[0]) ? key : NULL;
    if (!use_key) {
        snprintf(kbuf, sizeof(kbuf), "dom-%d", ctx->hit_serial++);
        use_key = kbuf;
    }
    for (size_t i = 0; i < ctx->builder->hit_count; i++) {
        if (!strcmp(ctx->builder->hits[i].key, use_key)) {
            char tmp[64];
            snprintf(tmp, sizeof(tmp), "%.48s-%d", use_key, ctx->hit_serial++);
            memcpy(kbuf, tmp, sizeof(kbuf));
            use_key = kbuf;
            break;
        }
    }
    struct ui_plan_hit *hit = push_hit(ctx->builder);
    hit->key = copy_text(use_key);
    hit->command = copy_text((on_click && on_click[0]) ? on_click : "none");
    hit->hover = (on_hover && on_hover[0]) ? copy_text(on_hover) : NULL;
    hit->x = hr.x; hit->y = hr.y; hit->width = hr.width; hit->height = hr.height;
}

static void bp_custom(void *vctx, void *userdata, double x, double y,
        double width, double height, double alpha) {
    struct builder_paint_ctx *ctx = vctx;
    const struct ui_dom_embed *em = userdata;
    if (!em) return;
    double sc = ctx->builder->scale;
    double ox = ctx->ox + x * sc, oy = ctx->oy + y * sc;
    struct ui_irect parent = bp_cur_clip(ctx);
    if (em->image_asset) {
        if (parent.width <= 0 || parent.height <= 0) return;
        struct ui_draw *op = push_draw(ctx->builder);
        op->kind = UI_DRAW_ASSET;
        op->asset = em->image_asset;
        op->x = ox; op->y = oy;
        op->width = width * sc; op->height = height * sc;
        uint32_t a = (uint32_t)(fmax(0.0, fmin(1.0, alpha)) * 255.0 + 0.5);
        op->rgba = 0xffffff00u | a;
        set_clip(op, &parent);
        return;
    }
    for (size_t i = 0; i < em->op_count; i++) {
        const struct ui_dom_embed_op *src = &em->ops[i];
        struct ui_irect c = {
            src->clip[0] + (int)llround(ox), src->clip[1] + (int)llround(oy),
            src->clip[2], src->clip[3]
        };
        struct ui_irect cl = intersect(parent, c);
        if (cl.width <= 0 || cl.height <= 0) continue;
        struct ui_draw *op = push_draw(ctx->builder);
        op->kind = src->kind;
        draw_from_shape(op, &src->shape);
        op->x += ox; op->y += oy;
        if (src->points && src->shape.point_count > 0) {
            size_t bytes = (size_t)src->shape.point_count * sizeof(double);
            double *pts = malloc(bytes);
            if (pts) {
                memcpy(pts, src->points, bytes);
                op->points = pts;
                op->point_count = src->shape.point_count;
            }
        }
        op->start = src->start; op->end = src->end;
        op->rotate = src->rotate; op->tint = src->tint; op->markup = src->markup;
        op->asset = src->asset;
        op->text = copy_text(src->text);
        op->font = copy_text(src->font);
        set_clip(op, &cl);
    }
    for (size_t i = 0; i < em->hit_count; i++) {
        const struct ui_dom_embed_hit *h = &em->hits[i];
        struct ui_irect hr = intersect(parent, (struct ui_irect){
            h->x + (int)llround(ox), h->y + (int)llround(oy), h->width, h->height
        });
        if (hr.width <= 0 || hr.height <= 0) continue;
        struct ui_plan_hit *hit = push_hit(ctx->builder);
        hit->key = copy_text(h->key);
        hit->command = copy_text(h->command);
        hit->hover = h->hover ? copy_text(h->hover) : NULL;
        hit->x = hr.x; hit->y = hr.y; hit->width = hr.width; hit->height = hr.height;
    }
}

static const struct css_painter builder_css_painter = {
    .shape = bp_shape,
    .text = bp_text,
    .hit = bp_hit,
    .clip_push = bp_clip_push,
    .clip_pop = bp_clip_pop,
    .custom = bp_custom,
};

void paint_css_doc_to_builder(struct css_doc *doc, struct ui_builder *builder,
        double ox, double oy, struct ui_irect base_clip) {
    struct builder_paint_ctx ctx = {
        .builder = builder, .ox = ox, .oy = oy, .clip_depth = 1, .hit_serial = 0
    };
    ctx.clips[0] = base_clip;
    css_doc_paint(doc, &builder_css_painter, &ctx);
}

static void record_asset_id(uint64_t id, uint64_t *ids, size_t *count, size_t limit) {
    if (!id) return;
    for (size_t i = 0; i < *count; i++) if (ids[i] == id) return;
    if (*count < limit) ids[(*count)++] = id;
}

static void build_el_tree(pv tree, const struct ui_source *source, double scale,
        uint32_t color, double fsize, struct ui_embed_vec *embeds,
        uint64_t *asset_ids, size_t *asset_count, size_t asset_limit,
        struct css_input_node *out, int depth) {
    memset(out, 0, sizeof(*out));
    if (depth > 34) return;
    if (!is_el_tree(tree)) {
        struct ui_lnode ln;
        memset(&ln, 0, sizeof(ln));
        ln.tree = tree;
        measure_node(&ln, source, scale, color, fsize);
        collect_asset_ids(&ln, asset_ids, asset_count, asset_limit);
        struct ui_builder lb = { .scale = scale, .size = fsize, .color = color };
        int serial = 0;
        index_tree(&ln, &serial);
        struct ui_irect lcanvas = { 0, 0, (int)ceil(ln.width), (int)ceil(ln.height) };
        place_node(&lb, &ln, (struct ui_rect){ 0, 0, ln.width, ln.height }, lcanvas);
        struct ui_dom_embed em = { 0 };
        if (lb.draw_count > 0) {
            em.ops = calloc(lb.draw_count, sizeof(*em.ops));
            if (em.ops) {
                em.op_count = lb.draw_count;
                for (size_t i = 0; i < lb.draw_count; i++) {
                    em.ops[i].kind = lb.draw[i].kind;
                    shape_from_draw(&em.ops[i].shape, &lb.draw[i]);
                    em.ops[i].points = lb.draw[i].points;
                    lb.draw[i].points = NULL;
                    em.ops[i].start = lb.draw[i].start;
                    em.ops[i].end = lb.draw[i].end;
                    em.ops[i].rotate = lb.draw[i].rotate;
                    em.ops[i].tint = lb.draw[i].tint;
                    em.ops[i].markup = lb.draw[i].markup;
                    em.ops[i].asset = lb.draw[i].asset;
                    em.ops[i].text = lb.draw[i].text; lb.draw[i].text = NULL;
                    em.ops[i].font = lb.draw[i].font; lb.draw[i].font = NULL;
                    memcpy(em.ops[i].clip, lb.draw[i].clip, sizeof(em.ops[i].clip));
                }
            }
        }
        if (lb.hit_count > 0) {
            em.hits = calloc(lb.hit_count, sizeof(*em.hits));
            if (em.hits) {
                em.hit_count = lb.hit_count;
                for (size_t i = 0; i < lb.hit_count; i++) {
                    em.hits[i].key = lb.hits[i].key; lb.hits[i].key = NULL;
                    em.hits[i].command = lb.hits[i].command; lb.hits[i].command = NULL;
                    em.hits[i].hover = lb.hits[i].hover; lb.hits[i].hover = NULL;
                    em.hits[i].x = lb.hits[i].x; em.hits[i].y = lb.hits[i].y;
                    em.hits[i].width = lb.hits[i].width; em.hits[i].height = lb.hits[i].height;
                }
            }
        }
        free_draw(lb.draw, lb.draw_count);
        free_hits(lb.hits, lb.hit_count);
        size_t idx = embed_vec_push(embeds, em);
        char sbuf[96];
        snprintf(sbuf, sizeof(sbuf), "width: %.3fpx; height: %.3fpx; flex-shrink: 0;",
            ln.width / scale, ln.height / scale);
        out->tag = "div";
        out->style = arena_duplicate(sbuf);
        out->userdata = (void *)(uintptr_t)(idx + 1);
        return;
    }
    const char *tag = text_value(pv_car(pv_cdr(tree)));
    pv props = pv_cdr(pv_cdr(tree));
    out->tag = tag ? tag : "div";
    out->key = text_value(plist_get(props, "KEY"));
    out->id = text_value(plist_get(props, "ID"));
    out->class_list = text_value(plist_get(props, "CLASS"));
    out->style = text_value(plist_get(props, "STYLE"));
    out->text = text_value(plist_get(props, "TEXT"));
    pv oc = plist_get(props, "ON-CLICK");
    if (!pv_nilp(oc) && pv_symbolp(oc)) out->on_click = arena_lower(pv_symbol_name(oc));
    pv oh = plist_get(props, "ON-HOVER");
    if (!pv_nilp(oh) && pv_symbolp(oh)) out->on_hover = arena_lower(pv_symbol_name(oh));

    const char *img_src = NULL;
    pv data = plist_get(props, "DATA");
    size_t dcount = list_length(data);
    if (dcount > 0) {
        struct css_input_attr *attrs = arena_alloc(dcount * sizeof(*attrs));
        size_t ai = 0;
        for (pv t = data; pv_consp(t) && ai < dcount; t = pv_cdr(t)) {
            pv pair = pv_car(t);
            if (!pv_consp(pair) || !pv_symbolp(pv_car(pair))) continue;
            const char *kname = arena_lower(pv_symbol_name(pv_car(pair)));
            size_t alen = strlen(kname) + 6;
            char *aname = arena_alloc(alen);
            snprintf(aname, alen, "data-%s", kname);
            const char *aval = text_value(pv_cdr(pair));
            attrs[ai].name = aname;
            attrs[ai].value = aval ? aval : "";
            if (strcmp(out->tag, "img") == 0 && strcmp(aname, "data-src") == 0 && aval && *aval)
                img_src = aval;
            ai++;
        }
        out->attrs = attrs;
        out->attr_count = ai;
    }

    if (img_src && ui_server && source && source->loader) {
        const char *resolved = img_src;
        if (img_src[0] != '/' && source->directory && source->directory[0] == '/') {
            size_t len = strlen(source->directory) + strlen(img_src) + 1;
            char *joined = arena_alloc(len);
            snprintf(joined, len, "%s%s", source->directory, img_src);
            resolved = joined;
        }
        uint64_t aid = tomoe_ui_asset_load(ui_server, source->owner, source->source_id, 1, resolved, "");
        if (aid) {
            record_asset_id(aid, asset_ids, asset_count, asset_limit);
            struct ui_dom_embed em = { .image_asset = aid };
            size_t idx = embed_vec_push(embeds, em);
            out->userdata = (void *)(uintptr_t)(idx + 1);
        }
    }

    pv children = plist_get(props, "CHILDREN");
    size_t ccount = list_length(children);
    if (ccount > 0) {
        struct css_input_node *kids = arena_alloc(ccount * sizeof(*kids));
        size_t ci = 0;
        for (pv t = children; pv_consp(t) && ci < ccount; t = pv_cdr(t))
            build_el_tree(pv_car(t), source, scale, color, fsize, embeds,
                asset_ids, asset_count, asset_limit, &kids[ci++], depth + 1);
        out->children = kids;
        out->child_count = ci;
    }
}

static struct ui_cached_plan *plan_find_identity(const char *identity) {
    for (size_t i = 0; i < UI_PLAN_CACHE; i++)
        if (plan_cache[i].used && !strcmp(plan_cache[i].identity, identity))
            return &plan_cache[i];
    return NULL;
}

static struct ui_cached_plan *plan_find_id(uint64_t id) {
    for (size_t i = 0; i < UI_PLAN_CACHE; i++)
        if (plan_cache[i].used && plan_cache[i].id == id) return &plan_cache[i];
    return NULL;
}

static size_t node_total(const struct ui_lnode *node) {
    size_t total = 1;
    for (size_t i = 0; i < node->child_count; i++) total += node_total(node->children[i]);
    return total;
}

static void collect_measurement(const struct ui_lnode *node, double *out, size_t *at) {
    out[(*at)++] = node->width;
    out[(*at)++] = node->height;
    out[(*at)++] = (double)node->asset_id;
    out[(*at)++] = node->asset_available ? 1 : 0;
    for (size_t i = 0; i < node->child_count; i++)
        collect_measurement(node->children[i], out, at);
}

static bool measurement_matches(const struct ui_cached_plan *entry,
        const double *measure, size_t count) {
    return entry->measure && entry->measure_count == count &&
        !memcmp(entry->measure, measure, count * 4 * sizeof(double));
}

static void store_measurement(struct ui_cached_plan *entry, const double *measure,
        size_t count) {
    free(entry->measure);
    entry->measure = NULL;
    entry->measure_count = 0;
    if (!count) return;
    entry->measure = malloc(count * 4 * sizeof(double));
    if (!entry->measure) pv_error("Cannot allocate shell plan cache.");
    memcpy(entry->measure, measure, count * 4 * sizeof(double));
    entry->measure_count = count;
}

static struct ui_cached_plan *plan_insert(const char *identity, const char *arguments) {
    if (plan_cache_count >= UI_PLAN_CACHE && !make_plan_room()) return NULL;
    for (size_t i = 0; i < UI_PLAN_CACHE; i++) {
        struct ui_cached_plan *entry = &plan_cache[i];
        if (entry->used) continue;
        memset(entry, 0, sizeof(*entry));
        entry->used = true;
        entry->identity = strdup(identity);
        entry->arguments = strdup(arguments);
        if (!entry->identity || !entry->arguments) {
            free(entry->identity);
            free(entry->arguments);
            memset(entry, 0, sizeof(*entry));
            pv_error("Cannot allocate shell plan cache.");
        }
        plan_cache_count++;
        return entry;
    }
    pv_error("Cannot allocate shell plan cache.");
}

static char *printed(pv value) {
    char *text = pv_print_alloc(value);
    if (!text) pv_error("Cannot allocate shell plan signature.");
    return text;
}

static void draw_plan(struct ui_cached_plan *entry, struct ui_lnode *measured,
        int width, int height, struct ui_builder *builder, pv background) {
    struct ui_builder local = *builder;
    int serial = 0;
    index_tree(measured, &serial);
    struct ui_irect canvas = { 0, 0, width, height };
    fill_rect(&local, canvas, background, pv_nil(), 0, 0, &canvas);
    struct ui_rect root = { 0, 0, (double)width, (double)height };
    place_node(&local, measured, root, canvas);
    entry->draw = local.draw;
    entry->draw_count = local.draw_count;
    entry->hits = local.hits;
    entry->hit_count = local.hit_count;
}

static pv plan_value(const struct ui_source *source, pv name,
        const char *output, int64_t x, int64_t y, int64_t width, int64_t height,
        pv declaration, bool slide, pv attach_axes, pv blur,
        uint64_t plan_id) {
    pv keys[16], values[16];
    int count = 0;
    pv layer = plist_get(declaration, "LAYER");
    pv click_through = plist_get(declaration, "CLICK-THROUGH");
    pv attach = plist_get(declaration, "ATTACH");
    keys[count] = pv_keyword("OWNER");
    values[count++] = pv_string(source->owner, strlen(source->owner));
    keys[count] = pv_keyword("SOURCE-ID");
    values[count++] = pv_uint(source->source_id);
    keys[count] = pv_keyword("NAME");
    values[count++] = name;
    keys[count] = pv_keyword("OUTPUT");
    values[count++] = pv_string(output, strlen(output));
    keys[count] = pv_keyword("X");
    values[count++] = pv_int(x);
    keys[count] = pv_keyword("Y");
    values[count++] = pv_int(y);
    keys[count] = pv_keyword("WIDTH");
    values[count++] = pv_int(width);
    keys[count] = pv_keyword("HEIGHT");
    values[count++] = pv_int(height);
    keys[count] = pv_keyword("LAYER");
    values[count++] = layer;
    keys[count] = pv_keyword("CLICK-THROUGH");
    values[count++] = pv_bool(!pv_nilp(click_through));
    keys[count] = pv_keyword("SLIDE");
    values[count++] = pv_bool(slide);
    keys[count] = pv_keyword("ATTACH");
    values[count++] = attach;
    keys[count] = pv_keyword("ATTACH-AXES");
    values[count++] = attach_axes;
    keys[count] = pv_keyword("BLUR");
    values[count++] = blur;
    keys[count] = pv_keyword("PLAN-ID");
    values[count++] = pv_uint(plan_id);
    pv plan = pv_nil();
    for (int i = count - 1; i >= 0; i--) {
        plan = pv_cons(values[i], plan);
        plan = pv_cons(keys[i], plan);
    }
    return plan;
}

static pv list_append(pv list, pv tail) {
    if (pv_nilp(list)) return tail;
    return pv_cons(pv_car(list), list_append(pv_cdr(list), tail));
}

static int64_t follow_position(int64_t position, int64_t size, int64_t view_start, int64_t view_size) {
    int64_t end = view_start + view_size;
    if (position >= end) return end - (size < view_size ? size : view_size);
    if (position + size <= view_start) return view_start;
    return position;
}

static bool signed32(int64_t value) {
    return value >= INT32_MIN && value <= INT32_MAX;
}

static bool keyword_in(pv list, const char *name) {
    for (pv tail = list; pv_consp(tail); tail = pv_cdr(tail))
        if (keyword_is(pv_car(tail), name)) return true;
    return false;
}

struct ui_area {
    pv plist;
    char *name;
    int64_t x, y, width, height;
};

static void reserve_area(struct ui_area *area, pv anchors, int64_t amount) {
    bool top = keyword_in(anchors, "TOP"), right = keyword_in(anchors, "RIGHT");
    bool bottom = keyword_in(anchors, "BOTTOM"), left = keyword_in(anchors, "LEFT");
    if (top && !bottom && left == right) {
        int64_t delta = amount < area->height ? amount : area->height;
        area->y += delta;
        area->height -= delta;
    } else if (bottom && !top && left == right) {
        area->height -= amount < area->height ? amount : area->height;
    } else if (left && !right && top == bottom) {
        int64_t delta = amount < area->width ? amount : area->width;
        area->x += delta;
        area->width -= delta;
    } else if (right && !left && top == bottom) {
        area->width -= amount < area->width ? amount : area->width;
    }
}

struct ui_stack {
    pv name;
    char *output;
    int64_t offset;
};

static pv ui_resolve(int argc, pv *argv) {
    arena_reset();
    sub_cleanups_reset();
    pv declarations = argv[0], outputs = argv[1], workareas = argv[2];
    pv viewport = argc > 3 ? argv[3] : pv_nil();
    pv stylesheets = argc > 4 ? argv[4] : pv_nil();
    pv theme_env = argc > 5 ? argv[5] : pv_nil();
    bool theme_dark = pv_nilp(theme_env) ? true : !pv_nilp(plist_get(theme_env, "DARK"));
    bool reduced_motion = pv_nilp(theme_env) ? false : !pv_nilp(plist_get(theme_env, "REDUCED-MOTION"));
    sync_stylesheets(stylesheets, theme_dark, reduced_motion);
    check_list(declarations, 64, "Shell declarations");
    check_list(outputs, 64, "Shell outputs");

    size_t area_count = list_length(workareas);
    struct ui_area *areas = area_count ? arena_alloc(area_count * sizeof(*areas)) : NULL;
    size_t area_index = 0;
    for (pv tail = workareas; pv_consp(tail); tail = pv_cdr(tail)) {
        struct ui_area *area = &areas[area_index++];
        area->plist = pv_car(tail);
        pv name = plist_get(area->plist, "NAME");
        area->name = arena_duplicate(text_value(name));
        area->x = pv_get_int(plist_get(area->plist, "X"));
        area->y = pv_get_int(plist_get(area->plist, "Y"));
        area->width = pv_get_int(plist_get(area->plist, "WIDTH"));
        area->height = pv_get_int(plist_get(area->plist, "HEIGHT"));
    }

    struct ui_stack stacks[UI_MAX_PLANS];
    size_t stack_count = 0;
    pv plans[UI_MAX_PLANS];
    size_t plan_count = 0;
    const char *seen[UI_MAX_PLANS];
    size_t seen_count = 0;
    int64_t pixels = 0;

    for (pv tail = declarations; pv_consp(tail); tail = pv_cdr(tail)) {
        pv declaration = pv_car(tail);
        struct ui_source source;
        source.owner = text_value(plist_get(declaration, "OWNER"));
        if (!source.owner || !*source.owner || strlen(source.owner) > 65536)
            pv_error("Expected a bounded UI string without NUL characters.");
        pv source_value = plist_get(declaration, "SOURCE-ID");
        if (!pv_intp(source_value) || pv_get_int(source_value) < 0)
            pv_error("Invalid shell source identity.");
        source.source_id = pv_get_uint(source_value);
        source.directory = text_value(plist_get(declaration, "DIRECTORY"));
        source.loader = true;
        pv name = plist_get(declaration, "NAME");
        if (pv_nilp(name) || !pv_keywordp(name))
            pv_error("UI names and commands must be keywords.");
        const char *name_text = pv_symbol_name(name);
        if (!name_text || !*name_text || strlen(name_text) > 128)
            pv_error("Expected a bounded UI string without NUL characters.");
        size_t identity_length = strlen(source.owner) + strlen(name_text) + 2;
        char *identity = arena_alloc(identity_length);
        snprintf(identity, identity_length, "%s%c%s", source.owner, 0x1f, name_text);
        for (size_t i = 0; i < seen_count; i++)
            if (!strcmp(seen[i], identity)) {
                char buffer[512];
                pv_print(name, true, buffer, sizeof(buffer));
                pv_error("Duplicate owned shell surface %s.", buffer);
            }
        if (seen_count < UI_MAX_PLANS) seen[seen_count++] = identity;
        if (pv_nilp(plist_get(declaration, "VISIBLE"))) continue;
        for (pv output_tail = outputs; pv_consp(output_tail);
                output_tail = pv_cdr(output_tail)) {
            pv output = pv_car(output_tail);
            pv declared_output = plist_get(declaration, "OUTPUT");
            pv output_name = plist_get(output, "NAME");
            const char *output_text = text_value(output_name);
            if (!output_text) pv_error("Shell outputs need names.");
            if (!pv_nilp(declared_output)) {
                const char *wanted = text_value(declared_output);
                if (!wanted || strcmp(wanted, output_text)) continue;
            }
            pv scale_value = plist_get(output, "SCALE-120");
            double scale = pv_nilp(scale_value) ? 120.0 : (double)pv_get_int(scale_value);
            scale /= 120.0;
            pv placement = plist_get(declaration, "PLACEMENT");
            pv view = pv_nil();
            if (!pv_nilp(viewport)) {
                const char *view_output = text_value(plist_get(viewport, "OUTPUT"));
                if (view_output && !strcmp(view_output, output_text)) view = viewport;
            }
            pv base = (keyword_is(placement, "VIEW") && !pv_nilp(view)) ? view : output;
            pv anchors = plist_get(declaration, "ANCHORS");
            check_list(anchors, 4, "Shell anchors");
            int64_t margin_px[4] = { 0, 0, 0, 0 };
            pv margin = plist_get(declaration, "MARGIN");
            int margin_index = 0;
            for (pv margin_tail = margin; pv_consp(margin_tail) && margin_index < 4;
                    margin_tail = pv_cdr(margin_tail))
                margin_px[margin_index++] =
                    (int64_t)round_value(pv_get_double(pv_car(margin_tail)) * scale);
            int64_t ow = pv_get_int(plist_get(base, "WIDTH"));
            int64_t oh = pv_get_int(plist_get(base, "HEIGHT"));
            if (!(scale > 0)) pv_error("Shell output scale must be positive.");
            pv color = plist_get(declaration, "COLOR");
            pv font_size = plist_get(declaration, "FONT-SIZE");
            cur_resolve_ow = (double)ow;
            cur_resolve_oh = (double)oh;
            pv tree_pv = plist_get(declaration, "TREE");
            bool dom_root = is_el_tree(tree_pv);
            struct ui_lnode measured;
            memset(&measured, 0, sizeof(measured));
            measured.tree = tree_pv;
            uint32_t base_color = pv_nilp(color) ? UINT32_MAX : (uint32_t)pv_get_uint(color);
            double base_fsize = pv_nilp(font_size) ? 13.0 : pv_get_double(font_size);
            pv declared_width = plist_get(declaration, "WIDTH");
            pv declared_height = plist_get(declaration, "HEIGHT");
            bool def_w = true, def_h = true;
            int64_t fixed_w = 0, fixed_h = 0;
            if (keyword_in(anchors, "LEFT") && keyword_in(anchors, "RIGHT"))
                fixed_w = ow - margin_px[1] - margin_px[3];
            else if (!pv_nilp(declared_width) && pv_get_double(declared_width) > 0)
                fixed_w = (int64_t)round_value(scale * pv_get_double(declared_width));
            else
                def_w = false;
            if (keyword_in(anchors, "TOP") && keyword_in(anchors, "BOTTOM"))
                fixed_h = oh - margin_px[0] - margin_px[2];
            else if (!pv_nilp(declared_height) && pv_get_double(declared_height) > 0)
                fixed_h = (int64_t)round_value(scale * pv_get_double(declared_height));
            else
                def_h = false;
            struct ui_dom *dom = NULL;
            uint64_t dom_asset_ids[512];
            size_t dom_asset_count = 0;
            struct css_box dom_outer = { 0 };
            if (dom_root) {
                const char *name_lower = arena_lower(name_text);
                dom = ui_dom_acquire(ui_server, source.owner, name_lower, output_text, scale);
                if (!dom) pv_error("Cannot allocate CSS document for shell surface.");
                struct css_media media = {
                    .width = (double)ow / scale, .height = (double)oh / scale,
                    .scale = scale, .dark = active_theme_dark, .reduced_motion = active_reduced_motion
                };
                css_doc_set_media(dom->doc, &media);
                if (dom->sheet_hash != active_sheet_hash) {
                    struct css_sheet_desc descs[UI_MAX_SHEETS + 4];
                    size_t dcount = assemble_sheet_descs(descs, UI_MAX_SHEETS + 4, active_theme_dark);
                    css_doc_set_sheets(dom->doc, descs, dcount);
                    dom->sheet_hash = active_sheet_hash;
                }
                struct ui_embed_vec embeds = { 0 };
                struct css_input_node root_in;
                build_el_tree(tree_pv, &source, scale, base_color, base_fsize, &embeds,
                    dom_asset_ids, &dom_asset_count, 512, &root_in, 0);
                if (embeds.count > 0) fixup_embed_ptrs(&root_in, embeds.items);
                ui_dom_replace_embeds(dom, embeds.items, embeds.count);
                double now = layout_monotonic_seconds();
                css_doc_reconcile(dom->doc, &root_in, now);
                double lay_w = def_w ? ((double)fixed_w / scale) : ((double)ow / scale);
                double lay_h = def_h ? ((double)fixed_h / scale) : ((double)oh / scale);
                css_doc_layout_ex(dom->doc, lay_w, lay_h, def_w, def_h);
                double dl = -1.0;
                css_doc_tick(dom->doc, now, &dl);
                dom->next_deadline = dl;
                css_doc_root_outer_box(dom->doc, &dom_outer);
                measured.width = ceil(dom_outer.width * scale);
                measured.height = ceil(dom_outer.height * scale);
            } else {
                measure_node(&measured, &source, scale, base_color, base_fsize);
            }
            int64_t width = def_w ? fixed_w : (int64_t)ceil(measured.width);
            if (width < 1) width = 1;
            int64_t height = def_h ? fixed_h : (int64_t)ceil(measured.height);
            if (height < 1) height = 1;
            int64_t pad[4] = { 0, 0, 0, 0 };
            if (dom) {
                struct css_box ink;
                if (css_doc_ink_box(dom->doc, &ink)) {
                    double edges[4] = {
                        -ink.y, ink.x + ink.width - (double)width / scale,
                        ink.y + ink.height - (double)height / scale, -ink.x
                    };
                    for (int e = 0; e < 4; e++) {
                        double px = ceil(edges[e] * scale);
                        pad[e] = px > 0.0 ? (int64_t)fmin(px, 256.0 * scale) : 0;
                    }
                }
                dom->pad_top = (int)pad[0]; dom->pad_right = (int)pad[1];
                dom->pad_bottom = (int)pad[2]; dom->pad_left = (int)pad[3];
            }
            int64_t x = pv_get_int(plist_get(base, "X"));
            if (keyword_in(anchors, "LEFT")) x += margin_px[3];
            else if (keyword_in(anchors, "RIGHT")) x += ow - width - margin_px[1];
            else x += (ow - width) / 2;
            pv stack_value = plist_get(declaration, "STACK");
            int64_t stacked = 0;
            if (!pv_nilp(stack_value)) {
                for (size_t i = stack_count; i > 0; i--) {
                    if (pv_eq_keyword(stacks[i - 1].name, pv_symbol_name(stack_value)) &&
                            !strcmp(stacks[i - 1].output, output_text)) {
                        stacked = stacks[i - 1].offset;
                        break;
                    }
                }
            }
            int64_t y = pv_get_int(plist_get(base, "Y")) + stacked;
            if (keyword_in(anchors, "TOP")) y += margin_px[0];
            else if (keyword_in(anchors, "BOTTOM")) y += oh - height - margin_px[2];
            else y += (oh - height) / 2;
            if (keyword_is(placement, "FOLLOW") && !pv_nilp(view)) {
                x = follow_position(x, width, pv_get_int(plist_get(view, "X")),
                    pv_get_int(plist_get(view, "WIDTH")));
                y = follow_position(y, height, pv_get_int(plist_get(view, "Y")),
                    pv_get_int(plist_get(view, "HEIGHT")));
            }
            x -= pad[3]; y -= pad[0];
            width += pad[1] + pad[3]; height += pad[0] + pad[2];
            struct ui_area *area = NULL;
            for (size_t i = 0; i < area_count; i++)
                if (areas[i].name && !strcmp(areas[i].name, output_text)) {
                    area = &areas[i];
                    break;
                }
            if (!signed32(x) || !signed32(y) || !signed32(width) || !signed32(height) ||
                    width * height > UI_MAX_SURFACE_BYTES)
                pv_error("Shell surface exceeds its physical canvas budget.");
            if (!pv_nilp(stack_value) && stack_count < UI_MAX_PLANS) {
                stacks[stack_count].name = stack_value;
                stacks[stack_count].output = arena_duplicate(output_text);
                stacks[stack_count].offset = stacked + height - pad[0] - pad[2] +
                    (int64_t)round_value(8 * scale);
                stack_count++;
            }
            pv background = plist_get(declaration, "BACKGROUND");
            pv trail = pv_nil();
            pv backdrop = pv_nil();
            pv shader_inputs = pv_nil();
            bool is_trail = pv_consp(background) && keyword_is(pv_car(background), "TRAIL");
            if (is_trail) {
                pv options = pv_cdr(background);
                pv cell = plist_get(options, "CELL");
                pv life = plist_get(options, "LIFE");
                pv steps = plist_get(options, "STEPS");
                pv color_value = plist_get(options, "COLOR");
                pv fps = plist_get(options, "FPS");
                pv idle = plist_get(options, "IDLE");
                trail = pv_list(8, pv_keyword("CELL"), pv_double(pv_get_double(cell) * scale),
                    pv_keyword("LIFE"), life ? life : pv_double(0),
                    pv_keyword("STEPS"), steps ? steps : pv_int(4),
                    pv_keyword("COLOR"), color_value ? color_value : pv_uint(0xb8e0ffffu));
                trail = list_append(trail, pv_list(4, pv_keyword("FPS"),
                    fps ? fps : pv_double(0), pv_keyword("IDLE"), idle ? idle : pv_double(0)));
            } else if (pv_consp(background)) {
                bool image = keyword_is(pv_car(background), "IMAGE");
                pv declaration_tree = pv_list(8,
                    pv_keyword("KIND"), pv_keyword(image ? "BACKDROP" : "SHADER"),
                    pv_keyword("SRC"), pv_car(pv_cdr(background)),
                    pv_keyword("WIDTH"), pv_int(width),
                    pv_keyword("HEIGHT"), pv_int(height));
                pv options = pv_cdr(pv_cdr(background));
                pv fps = plist_get(options, "FPS");
                pv idle = plist_get(options, "IDLE");
                pv glsl = plist_get(options, "GLSL");
                if (!image)
                    options = pv_list(6, pv_keyword("FPS"), fps ? fps : pv_double(0),
                        pv_keyword("IDLE"), idle ? idle : pv_double(0),
                        pv_keyword("GLSL"), glsl ? glsl : pv_nil());
                declaration_tree = list_append(declaration_tree, options);
                uint64_t id, packed;
                asset_measure(&source, declaration_tree, image ? 3 : 4, &id, &packed);
                backdrop = pv_list(3, pv_uint(id),
                    fps ? fps : pv_double(0), idle ? idle : pv_double(0));
                if (!image) {
                    pv given = pv_cdr(pv_cdr(background));
                    pv reach = plist_get(given, "REACH");
                    shader_inputs = pv_list(12,
                        pv_keyword("OPAQUE"), plist_get(given, "OPAQUE"),
                        pv_keyword("DATA"), plist_get(given, "DATA"),
                        pv_keyword("WINDOWS"), plist_get(given, "WINDOWS"),
                        pv_keyword("CLOCK"), plist_get(given, "CLOCK"),
                        pv_keyword("UNTIL"), plist_get(given, "UNTIL"),
                        pv_keyword("REACH"), pv_nilp(reach) ? pv_nil() :
                            pv_double(pv_get_double(reach) * scale));
                }
            }
            pv draw_background = (is_trail || !pv_nilp(backdrop)) ? pv_nil() : background;
            pv identity_value = pv_list(5,
                pv_string(source.owner, strlen(source.owner)), name,
                pv_string(output_text, strlen(output_text)), backdrop, trail);
            char *identity_text = printed(identity_value);
            pv arguments_value = dom_root
                ? pv_list(8, measured.tree, pv_int(width), pv_int(height),
                    pv_double(scale), draw_background, color, font_size, pv_uint(active_sheet_hash))
                : pv_list(7, measured.tree, pv_int(width), pv_int(height),
                    pv_double(scale), draw_background, color, font_size);
            char *arguments_text = printed(arguments_value);
            size_t nodes = node_total(&measured);
            double *measure = arena_alloc(nodes * 4 * sizeof(double));
            size_t measure_at = 0;
            collect_measurement(&measured, measure, &measure_at);
            struct ui_cached_plan *entry = plan_find_identity(identity_text);
            bool reuse = entry && !strcmp(entry->arguments, arguments_text) &&
                measurement_matches(entry, measure, nodes) &&
                (!dom_root || entry->dom == dom);
            if (entry && !reuse) {
                free(entry->arguments);
                entry->arguments = strdup(arguments_text);
                if (!entry->arguments) pv_error("Cannot allocate shell plan cache.");
                free_draw(entry->draw, entry->draw_count);
                free_hits(entry->hits, entry->hit_count);
                ui_dom_unref(entry->dom);
                entry->dom = NULL;
                entry->draw = NULL;
                entry->draw_count = entry->hit_count = 0;
                entry->hits = NULL;
                entry->id = ++next_plan_id;
                store_measurement(entry, measure, nodes);
            }
            if (!entry) {
                entry = plan_insert(identity_text, arguments_text);
                if (!entry) {
                    free(identity_text);
                    free(arguments_text);
                    pv_error("More than %d shell surface plans changed before one was presented.",
                        (int)UI_PLAN_CACHE);
                }
                entry->id = ++next_plan_id;
                store_measurement(entry, measure, nodes);
            }
            entry->touched = ++plan_clock;
            if (dom_root) {
                dom->has_bg = !pv_nilp(draw_background) && !pv_consp(draw_background);
                dom->bg_rgba = dom->has_bg ? (uint32_t)pv_get_uint(draw_background) : 0;
                if (entry->dom != dom) {
                    ui_dom_unref(entry->dom);
                    entry->dom = dom;
                    ui_dom_ref(dom);
                }
            }
            if (!reuse || (!entry->draw && !dom_root)) {
                struct ui_builder builder;
                memset(&builder, 0, sizeof(builder));
                builder.scale = scale;
                builder.color = base_color;
                builder.size = base_fsize;
                if (dom_root) {
                    struct ui_irect canvas = { 0, 0, (int)width, (int)height };
                    struct ui_irect content = { (int)pad[3], (int)pad[0],
                        (int)(width - pad[1] - pad[3]), (int)(height - pad[0] - pad[2]) };
                    fill_rect(&builder, content, draw_background, pv_nil(), 0, 0, &canvas);
                    paint_css_doc_to_builder(dom->doc, &builder, (double)pad[3], (double)pad[0], canvas);
                    entry->draw = builder.draw;
                    entry->draw_count = builder.draw_count;
                    entry->hits = builder.hits;
                    entry->hit_count = builder.hit_count;
                } else {
                    draw_plan(entry, &measured, (int)width, (int)height, &builder, draw_background);
                }
            }
            if (entry->draw_count || dom_root) pixels += width * height;
            if (plan_count >= UI_MAX_PLANS || pixels > UI_MAX_TOTAL_BYTES)
                pv_error("Shell surface set exceeds its canvas budget.");
            pv assets = pv_nil();
            uint64_t asset_ids[512];
            size_t asset_count = 0;
            if (dom_root) {
                for (size_t i = 0; i < dom_asset_count; i++) asset_ids[asset_count++] = dom_asset_ids[i];
            } else {
                collect_asset_ids(&measured, asset_ids, &asset_count, 512);
            }
            for (size_t i = asset_count; i > 0; i--) assets = pv_cons(pv_uint(asset_ids[i - 1]), assets);
            if (!pv_nilp(backdrop))
                assets = list_append(assets, pv_list(1, pv_car(backdrop)));
            pv blur = plist_get(declaration, "BLUR");
            pv blur_value = pv_nilp(blur) ? pv_nil() :
                pv_int((int64_t)round_value(scale * pv_get_double(blur)));
            if (dom_root) {
                dom->has_blur_box = false;
                bool padded = pad[0] || pad[1] || pad[2] || pad[3];
                if (pv_nilp(blur) && css_doc_backdrop_blur(dom->doc) > 0.0) {
                    double brad = css_doc_backdrop_radius(dom->doc);
                    blur_value = pv_int((int64_t)round_value(brad * scale));
                    if (brad >= 0.0 && dom_outer.content_width > 0.0 && dom_outer.content_height > 0.0 &&
                            (padded || dom_outer.content_x > 0.5 || dom_outer.content_y > 0.5 ||
                             dom_outer.content_width < dom_outer.width - 0.5 ||
                             dom_outer.content_height < dom_outer.height - 0.5)) {
                        dom->has_blur_box = true;
                        dom->blur_x = (double)pad[3] + dom_outer.content_x * scale;
                        dom->blur_y = (double)pad[0] + dom_outer.content_y * scale;
                        dom->blur_w = dom_outer.content_width * scale;
                        dom->blur_h = dom_outer.content_height * scale;
                    }
                } else if (!pv_nilp(blur) && padded) {
                    dom->has_blur_box = true;
                    dom->blur_x = (double)pad[3];
                    dom->blur_y = (double)pad[0];
                    dom->blur_w = (double)(width - pad[1] - pad[3]);
                    dom->blur_h = (double)(height - pad[0] - pad[2]);
                }
            }
            pv attach_axes = plist_get(declaration, "ATTACH-AXES");
            if (pv_nilp(attach_axes)) attach_axes = pv_list(2, pv_keyword("X"), pv_keyword("Y"));
            bool slide = !pv_nilp(plist_get(declaration, "SLIDE")) ||
                keyword_is(placement, "FOLLOW");
            pv plan = plan_value(&source, name, output_text, x, y, width, height,
                declaration, slide, attach_axes, blur_value, entry->id);
            if (!pv_nilp(assets)) plan = list_append(plan,
                pv_list(2, pv_keyword("ASSETS"), assets));
            if (!pv_nilp(backdrop)) plan = list_append(plan,
                pv_list(2, pv_keyword("BACKDROP"), backdrop));
            if (!pv_nilp(shader_inputs)) plan = list_append(plan,
                pv_list(2, pv_keyword("SHADER-INPUTS"), shader_inputs));
            if (!pv_nilp(trail)) plan = list_append(plan,
                pv_list(2, pv_keyword("TRAIL"), trail));
            free(identity_text);
            free(arguments_text);
            plans[plan_count++] = plan;
            if (area && pv_get_double(plist_get(declaration, "EXCLUSIVE-ZONE")) > 0) {
                int64_t zone = (int64_t)round_value(scale *
                    pv_get_double(plist_get(declaration, "EXCLUSIVE-ZONE")));
                reserve_area(area, anchors, zone);
            }
        }
    }
    pv plan_list = pv_nil();
    for (size_t i = plan_count; i > 0; i--) plan_list = pv_cons(plans[i - 1], plan_list);
    pv area_list = pv_nil();
    for (size_t i = area_count; i > 0; i--) {
        struct ui_area *area = &areas[i - 1];
        pv plist = pv_nil();
        pv tail = area->plist;
        while (pv_consp(tail)) {
            pv key = pv_car(tail), rest = pv_cdr(tail);
            if (!pv_consp(rest)) break;
            pv value = pv_car(rest);
            if (pv_eq_keyword(key, "X")) value = pv_int(area->x);
            else if (pv_eq_keyword(key, "Y")) value = pv_int(area->y);
            else if (pv_eq_keyword(key, "WIDTH")) value = pv_int(area->width);
            else if (pv_eq_keyword(key, "HEIGHT")) value = pv_int(area->height);
            plist = list_append(plist, pv_list(2, key, value));
            tail = pv_cdr(rest);
        }
        area_list = pv_cons(plist, area_list);
    }
    sub_cleanups_reset();
    pv result = pv_cons(area_list, pv_nil());
    result = pv_cons(plan_list, result);
    return result;
}

static int32_t layer_index(pv layer) {
    if (keyword_is(layer, "BACKGROUND")) return 0;
    if (keyword_is(layer, "BOTTOM")) return 1;
    if (keyword_is(layer, "TOP")) return 2;
    if (keyword_is(layer, "OVERLAY")) return 3;
    if (keyword_is(layer, "SCREENSHOT")) return UI_LAYER_SCREENSHOT;
    pv_error("Unsupported shell layer.");
}

static bool truthy(pv value) {
    return !pv_nilp(value);
}

static int attach_axes_bits(pv axes) {
    int bits = 0;
    if (keyword_in(axes, "X")) bits |= 1;
    if (keyword_in(axes, "Y")) bits |= 2;
    return bits;
}

#define STAGE_FAILED(...) do { snprintf(message, size, __VA_ARGS__); return false; } while (0)

static bool stage_surface(pv plan, const char **failed_owner, char *message, size_t size) {
    pv name = plist_get(plan, "NAME");
    const char *owner = text_value(plist_get(plan, "OWNER"));
    *failed_owner = owner;
    const char *output = text_value(plist_get(plan, "OUTPUT"));
    char name_buffer[256];
    const char *symbol = pv_symbol_name(name);
    size_t name_length = symbol ? strlen(symbol) : 0;
    if (name_length >= sizeof(name_buffer)) STAGE_FAILED("Cannot prepare a shell surface of %s: its name is too long.", owner ? owner : "");
    for (size_t i = 0; i < name_length; i++) {
        char letter = symbol[i];
        name_buffer[i] = letter >= 'A' && letter <= 'Z' ? (char)(letter - 'A' + 'a') : letter;
    }
    name_buffer[name_length] = 0;
    const char *name_text = name_buffer;
    uint64_t source_id = pv_get_uint(plist_get(plan, "SOURCE-ID"));
    uint64_t plan_id = pv_get_uint(plist_get(plan, "PLAN-ID"));
    pv blur = plist_get(plan, "BLUR");
    pv attach = plist_get(plan, "ATTACH");
    struct ui_cached_plan *entry = plan_find_id(plan_id);
    int status = tomoe_present_ui_surface(ui_server, owner, source_id, name_text,
        output ? output : "", plan_id,
        (int)pv_get_int(plist_get(plan, "X")), (int)pv_get_int(plist_get(plan, "Y")),
        (int)pv_get_int(plist_get(plan, "WIDTH")),
        (int)pv_get_int(plist_get(plan, "HEIGHT")),
        layer_index(plist_get(plan, "LAYER")),
        truthy(plist_get(plan, "CLICK-THROUGH")) ? 1 : 0,
        truthy(plist_get(plan, "SLIDE")) ? 1 : 0,
        pv_nilp(blur) ? -1 : (int)pv_get_int(blur),
        pv_nilp(attach) ? 0 : (uint32_t)pv_get_uint(attach),
        attach_axes_bits(plist_get(plan, "ATTACH-AXES")), entry && (entry->draw_count || entry->dom));
    if (status != 1 && status != 2) {
        STAGE_FAILED("Cannot prepare shell surface %s of %s.", name_text, owner ? owner : "");
    }
    pv inputs = plist_get(plan, "SHADER-INPUTS");
    if (pv_consp(inputs)) {
        double data[192];
        uint32_t windows[8];
        int data_count = 0, window_count = 0;
        for (pv tail = plist_get(inputs, "DATA"); pv_consp(tail) && data_count < 192;
                tail = pv_cdr(tail))
            data[data_count++] = pv_get_double(pv_car(tail));
        for (pv tail = plist_get(inputs, "WINDOWS"); pv_consp(tail) && window_count < 8;
                tail = pv_cdr(tail))
            windows[window_count++] = (uint32_t)pv_get_uint(pv_car(tail));
        pv clock = plist_get(inputs, "CLOCK");
        pv until = plist_get(inputs, "UNTIL");
        pv reach = plist_get(inputs, "REACH");
        if (!tomoe_present_ui_shader_inputs(ui_server, data, data_count, windows, window_count,
                !pv_nilp(clock), pv_nilp(clock) ? 0 : pv_get_double(clock),
                pv_nilp(until) ? -1 : pv_get_double(until),
                pv_nilp(reach) ? 0 : pv_get_double(reach),
                truthy(plist_get(inputs, "OPAQUE"))))
            STAGE_FAILED("Cannot prepare the shader inputs of surface %s of %s.", name_text, owner ? owner : "");
    }
    if (status != 1) return true;
    if (!entry) STAGE_FAILED("Cannot prepare retained shell rendering: surface %s of %s has no resolved plan %llu.", name_text, owner ? owner : "", (unsigned long long)plan_id);
    if (entry->dom && !tomoe_present_ui_dom(ui_server, entry->dom))
        STAGE_FAILED("Cannot attach CSS document to surface %s of %s.", name_text, owner ? owner : "");
    pv assets = plist_get(plan, "ASSETS");
    for (pv asset = assets; pv_consp(asset); asset = pv_cdr(asset))
        if (!tomoe_present_ui_asset_ref(ui_server, pv_get_uint(pv_car(asset))))
            STAGE_FAILED("Cannot prepare retained shell rendering: surface %s of %s lost asset %llu.", name_text, owner ? owner : "", (unsigned long long)pv_get_uint(pv_car(asset)));
    pv backdrop = plist_get(plan, "BACKDROP");
    if (pv_consp(backdrop)) {
        pv id = pv_car(backdrop);
        if (!pv_nilp(id) && !tomoe_present_ui_backdrop(ui_server, pv_get_uint(id),
                pv_get_double(pv_car(pv_cdr(backdrop))),
                pv_get_double(pv_car(pv_cdr(pv_cdr(backdrop))))))
            STAGE_FAILED("Cannot prepare retained shell rendering: surface %s of %s cannot take backdrop %llu.", name_text, owner ? owner : "", (unsigned long long)pv_get_uint(id));
    }
    pv trail = plist_get(plan, "TRAIL");
    if (pv_consp(trail)) {
        pv idle = plist_get(trail, "IDLE");
        if (!tomoe_present_ui_trail(ui_server, pv_get_double(plist_get(trail, "CELL")),
                pv_get_double(plist_get(trail, "LIFE")),
                (int)pv_get_int(plist_get(trail, "STEPS")),
                (uint32_t)pv_get_uint(plist_get(trail, "COLOR")),
                pv_get_double(plist_get(trail, "FPS")),
                pv_nilp(idle) ? 0 : pv_get_double(idle)))
            STAGE_FAILED("Cannot prepare retained shell rendering: surface %s of %s cannot take its trail.", name_text, owner ? owner : "");
    }
    for (size_t i = 0; i < entry->draw_count; i++) {
        struct ui_draw *op = &entry->draw[i];
        if (!tomoe_present_ui_clip(ui_server, op->clip[0], op->clip[1],
                op->clip[2], op->clip[3]))
            STAGE_FAILED("Cannot prepare retained shell rendering: surface %s of %s cannot clip draw %zu.", name_text, owner ? owner : "", i);
        int ok = 0;
        switch (op->kind) {
        case UI_DRAW_SHAPE: {
            struct ui_shape shape;
            memset(&shape, 0, sizeof(shape));
            shape.x = op->x;
            shape.y = op->y;
            shape.width = op->width;
            shape.height = op->height;
            shape.radius = op->radius;
            shape.stroke = op->stroke;
            shape.rgba = op->rgba;
            shape.fill = op->fill;
            shape.stop_count = op->stop_count;
            shape.shadow_count = op->shadow_count;
            memcpy(shape.geometry, op->geometry, sizeof(shape.geometry));
            memcpy(shape.stop_at, op->stop_at, sizeof(op->stop_at));
            memcpy(shape.stop_rgba, op->stop_rgba, sizeof(op->stop_rgba));
            memcpy(shape.shadow, op->shadow, sizeof(op->shadow));
            memcpy(shape.shadow_rgba, op->shadow_rgba, sizeof(op->shadow_rgba));
            memcpy(shape.shadow_inset, op->shadow_inset, sizeof(op->shadow_inset));
            shape.points = op->points;
            shape.point_count = op->point_count;
            ok = tomoe_present_ui_shape(ui_server, &shape);
            break;
        }
        case UI_DRAW_TEXT:
            ok = tomoe_present_ui_text(ui_server, op->x, op->y, op->text, op->font,
                op->width, op->height, op->rgba, op->rotate, op->markup);
            break;
        case UI_DRAW_ASSET:
            ok = tomoe_present_ui_asset(ui_server, op->asset, op->x, op->y,
                op->width, op->height, op->tint, op->rgba);
            break;
        case UI_DRAW_ARC:
            ok = tomoe_present_ui_arc(ui_server, op->x, op->y, op->width, op->height,
                op->start, op->end, op->rgba);
            break;
        }
        if (!ok) STAGE_FAILED("Cannot prepare retained shell rendering: surface %s of %s cannot take draw %zu of kind %d.", name_text, owner ? owner : "", i, (int)op->kind);
    }
    for (size_t i = 0; i < entry->hit_count; i++) {
        struct ui_plan_hit *hit = &entry->hits[i];
        if (!tomoe_present_ui_hit(ui_server, hit->key, hit->command,
                hit->hover ? hit->hover : "", hit->x, hit->y, hit->width, hit->height))
            STAGE_FAILED("Cannot prepare retained shell rendering: surface %s of %s cannot take hit %zu.", name_text, owner ? owner : "", i);
    }
    if (!tomoe_present_ui_end(ui_server))
        STAGE_FAILED("Cannot prepare retained shell rendering: surface %s of %s cannot finish.", name_text, owner ? owner : "");
    return true;
}

#undef STAGE_FAILED

static pv ui_stage(int argc, pv *argv) {
    pv failures = pv_nil();
    for (pv tail = argv[0]; pv_consp(tail); tail = pv_cdr(tail)) {
        pv plan = pv_car(tail);
        const char *owner = NULL;
        char message[640];
        if (stage_surface(plan, &owner, message, sizeof(message))) continue;
        const char *symbol = pv_symbol_name(plist_get(plan, "NAME"));
        const char *output = text_value(plist_get(plan, "OUTPUT"));
        char name[256] = { 0 };
        for (size_t i = 0; symbol && symbol[i] && i + 1 < sizeof(name); i++)
            name[i] = symbol[i] >= 'A' && symbol[i] <= 'Z' ? (char)(symbol[i] - 'A' + 'a') : symbol[i];
        tomoe_present_ui_cancel(ui_server, owner ? owner : "", name, output ? output : "");
        failures = pv_cons(pv_list(2, pv_cstring(owner ? owner : ""), pv_cstring(message)), failures);
    }
    plan_staged = plan_clock;
    return pv_nreverse(failures);
}
static pv ui_shell_viewport(int argc, pv *argv) {
    pv outputs = argv[0], data = argv[1];
    pv focal = pv_nil();
    for (pv tail = data; pv_consp(tail); tail = pv_cdr(tail)) {
        pv entry = pv_car(tail);
        if (!pv_consp(entry)) continue;
        if (keyword_is(pv_car(entry), "FOCAL-FRAME")) {
            focal = pv_cdr(entry);
            break;
        }
    }
    if (!pv_consp(focal)) return pv_nil();
    pv output_name = plist_get(focal, "OUTPUT");
    const char *focal_output = text_value(output_name);
    if (!focal_output) return pv_nil();
    static const char *edges[] = { "LEFT", "TOP", "WIDTH", "HEIGHT" };
    for (int i = 0; i < 4; i++) {
        pv value = plist_get(focal, edges[i]);
        if (pv_nilp(value) || !pv_intp(value)) return pv_nil();
        int64_t number = pv_get_int(value);
        if (!signed32(number)) return pv_nil();
    }
    for (pv tail = outputs; pv_consp(tail); tail = pv_cdr(tail)) {
        pv output = pv_car(tail);
        const char *name = text_value(plist_get(output, "NAME"));
        if (!name || strcmp(name, focal_output)) continue;
        pv scale_value = plist_get(output, "SCALE-120");
        double scale = pv_nilp(scale_value) ? 1 : (double)pv_get_int(scale_value) / 120.0;
        int64_t x = pv_get_int(plist_get(output, "X")) +
            (int64_t)round_value(scale * (double)pv_get_int(plist_get(focal, "LEFT")));
        int64_t y = pv_get_int(plist_get(output, "Y")) +
            (int64_t)round_value(scale * (double)pv_get_int(plist_get(focal, "TOP")));
        int64_t width = (int64_t)round_value(scale * (double)pv_get_int(plist_get(focal, "WIDTH")));
        int64_t height = (int64_t)round_value(scale * (double)pv_get_int(plist_get(focal, "HEIGHT")));
        if (width < 1) width = 1;
        if (height < 1) height = 1;
        return pv_list(10, pv_keyword("OUTPUT"), pv_string(name, strlen(name)),
            pv_keyword("X"), pv_int(x), pv_keyword("Y"), pv_int(y),
            pv_keyword("WIDTH"), pv_int(width), pv_keyword("HEIGHT"), pv_int(height));
    }
    return pv_nil();
}

static pv ui_asset_load(int argc, pv *argv) {
    const char *owner = text_value(argv[0]);
    uint64_t source_id = pv_get_uint(argv[1]);
    int kind = (int)pv_get_int(argv[2]);
    const char *path = text_value(argv[3]);
    const char *name = text_value(argv[4]);
    return pv_uint(tomoe_ui_asset_load(ui_server, owner, source_id, kind,
        path ? path : "", name ? name : ""));
}

static pv ui_asset_size(int argc, pv *argv) {
    return pv_uint(tomoe_ui_asset_size(ui_server, pv_get_uint(argv[0])));
}

static pv ui_assets_discard(int argc, pv *argv) {
    tomoe_ui_assets_discard(ui_server);
    return pv_nil();
}

static pv ui_stats(int argc, pv *argv) {
    const char *text = tomoe_ui_stats(ui_server);
    if (!text) pv_error("Cannot serialize shell statistics.");
    return pv_read(text, strlen(text));
}

void ui_layout_register_primitives(struct tomoe *server) {
    ui_server = server;
    prim_define("%ui-resolve", ui_resolve, 3, 6);
    prim_define("%ui-stage", ui_stage, 1, 1);
    prim_define("%ui-shell-viewport", ui_shell_viewport, 2, 2);
    prim_define("%ui-asset-load", ui_asset_load, 5, 5);
    prim_define("%ui-asset-size", ui_asset_size, 1, 1);
    prim_define("%ui-assets-discard", ui_assets_discard, 0, 0);
    prim_define("%ui-stats", ui_stats, 0, 0);
    cursor_effects_register_primitives(server);
}
