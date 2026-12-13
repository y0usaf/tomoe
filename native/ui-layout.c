#include "internal.h"
#include "pv.h"
#include "policy.h"
#include "ui.h"
#include "ui-assets.h"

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

static void to_lower_copy(char *dst, size_t cap, const char *src) {
    size_t i = 0;
    for (; src && src[i] && i + 1 < cap; i++)
        dst[i] = (src[i] >= 'A' && src[i] <= 'Z') ? (char)(src[i] - 'A' + 'a') : src[i];
    dst[i] = 0;
}

static char *arena_lower(const char *text) {
    char *copy = arena_duplicate(text);
    if (copy) to_lower_copy(copy, strlen(copy) + 1, copy);
    return copy;
}

static pv plist_get(pv plist, const char *name) {
    for (pv tail = plist; pv_consp(tail); ) {
        pv rest = pv_cdr(tail);
        if (!pv_consp(rest)) return pv_nil();
        if (pv_eq_keyword(pv_car(tail), name)) return pv_car(rest);
        tail = pv_cdr(rest);
    }
    return pv_nil();
}

static size_t list_length(pv list) {
    size_t count = 0;
    for (; pv_consp(list); list = pv_cdr(list)) count++;
    return count;
}

static void check_list(pv value, size_t limit, const char *description) {
    size_t count = 0;
    for (; pv_consp(value); value = pv_cdr(value))
        if (++count > limit) pv_error("%s exceeds its list budget.", description);
    if (!pv_nilp(value)) pv_error("%s must be a proper list.", description);
}

static const char *text_value(pv value) {
    return pv_nilp(value) ? NULL : pv_get_string(value, NULL);
}

static inline bool keyword_is(pv value, const char *name) { return pv_eq_keyword(value, name); }

static double prop_double(pv tree, const char *name, double fallback) {
    pv value = plist_get(tree, name);
    return pv_nilp(value) ? fallback : pv_get_double(value);
}

static double round_value(double number) {
    return number < 0 ? -floor(-number + 0.5) : floor(number + 0.5);
}

static pv node_color(pv tree, pv kind, const char *name) {
    pv value = plist_get(tree, name);
    if (!pv_nilp(value)) return value;
    if (!strcmp(name, "TRACK")) return pv_uint(UINT32_C(0x313244ff));
    if (!strcmp(name, "COLOR")) {
        if (keyword_is(kind, "SEPARATOR")) return pv_uint(UINT32_C(0x45475aff));
        if (keyword_is(kind, "PROGRESS") || keyword_is(kind, "CIRCULAR-PROGRESS"))
            return pv_uint(UINT32_C(0x89b4faff));
    }
    return pv_nil();
}

static void padding_values(pv tree, double out[4]) {
    out[0] = out[1] = out[2] = out[3] = 0;
    int index = 0;
    for (pv value = plist_get(tree, "PADDING"); pv_consp(value) && index < 4; value = pv_cdr(value))
        out[index++] = pv_get_double(pv_car(value));
}

static void text_style(pv tree, double scale, uint32_t color, double size,
        double *physical, double *line_height, uint32_t *rgba) {
    double logical = prop_double(tree, "SIZE", size);
    double height = prop_double(tree, "LINE-HEIGHT", logical * 1.3);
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
    pv tree, kind;
    double width, height;
    uint64_t asset_id;
    bool asset_available;
    int index;
    size_t child_count;
    struct ui_lnode **children;
};

static const char *asset_path(const struct ui_source *source, pv tree, bool icon) {
    const char *raw = text_value(plist_get(tree, icon ? "PATH" : "SRC"));
    if (!raw || !*raw) return "";
    if (raw[0] == '/') return raw;
    if (!source->loader || !source->directory || source->directory[0] != '/')
        pv_error("Relative shell asset paths require a declaring source.");
    size_t length = strlen(source->directory) + strlen(raw) + 1;
    char *joined = arena_alloc(length);
    snprintf(joined, length, "%s%s", source->directory, raw);
    return joined;
}

static void asset_measure(const struct ui_source *source, pv tree, int kind,
        uint64_t *id, uint64_t *packed) {
    if (!ui_server || !source->loader) pv_error("A visible UI asset requires an asset loader.");
    pv name_value = plist_get(tree, "NAME");
    const char *name = NULL, *path = "";
    if (kind == 2) {
        name = text_value(name_value);
        path = asset_path(source, tree, true);
    } else if (kind == 3) {
        const char *fit = text_value(plist_get(tree, "FIT"));
        path = asset_path(source, tree, false);
        char buffer[96];
        snprintf(buffer, sizeof(buffer), "%dx%d:%s",
            (int)pv_get_double(plist_get(tree, "WIDTH")),
            (int)pv_get_double(plist_get(tree, "HEIGHT")),
            fit ? arena_lower(fit) : "cover");
        name = arena_duplicate(buffer);
    } else if (kind == 4 && !pv_nilp(plist_get(tree, "GLSL"))) {
        path = text_value(plist_get(tree, "SRC"));
        name = "glsl";
    } else {
        path = asset_path(source, tree, false);
        name = kind == 4 ? "" : NULL;
    }
    pv match = pv_nilp(name_value) ? plist_get(tree, "SRC") : name_value;
    *id = tomoe_ui_asset_load(ui_server, source->owner, source->source_id, kind,
        path ? path : "", name ? name : "");
    if (!*id) print_error_value("UI asset loader returned an invalid asset identity: %s.", match);
    *packed = tomoe_ui_asset_size(ui_server, *id);
    if (*packed == UINT64_MAX) pv_error("Shell asset lost during preparation.");
    if (*packed && (!(*packed >> 32) || !(*packed & UINT32_MAX)))
        print_error_value("UI asset loader returned invalid packed dimensions: %s.", match);
}

static void measure_node(struct ui_lnode *node, const struct ui_source *source,
        double scale, uint32_t color, double size) {
    pv tree = node->tree;
    pv kind = node->kind = plist_get(tree, "KIND");
    pv children = plist_get(tree, "CHILDREN");
    size_t count = list_length(children);
    node->child_count = 0;
    node->children = count ? arena_alloc(count * sizeof(*node->children)) : NULL;
    for (pv tail = children; pv_consp(tail); tail = pv_cdr(tail)) {
        struct ui_lnode *child = arena_alloc(sizeof(*child));
        memset(child, 0, sizeof(*child));
        child->tree = pv_car(tail);
        measure_node(child, source, scale, color, size);
        node->children[node->child_count++] = child;
    }
    double width = 0, height = 0;
    if (keyword_is(kind, "ROW") || keyword_is(kind, "COLUMN") || keyword_is(kind, "BUTTON")) {
        bool horizontal = !keyword_is(kind, "COLUMN");
        double padding[4];
        padding_values(tree, padding);
        double gap = prop_double(tree, "GAP", keyword_is(kind, "BUTTON") ? 4 : 0);
        double main = scale * gap * (double)(node->child_count ? node->child_count - 1 : 0);
        double cross = 0;
        bool any = false;
        for (size_t i = 0; i < node->child_count; i++) {
            main += horizontal ? node->children[i]->width : node->children[i]->height;
            double value = horizontal ? node->children[i]->height : node->children[i]->width;
            if (!any || value > cross) { cross = value; any = true; }
        }
        width = (horizontal ? main : cross) + scale * (padding[1] + padding[3]);
        height = (horizontal ? cross : main) + scale * (padding[0] + padding[2]);
    } else if (keyword_is(kind, "STACK")) {
        for (size_t i = 0; i < node->child_count; i++) {
            if (node->children[i]->width > width) width = node->children[i]->width;
            if (node->children[i]->height > height) height = node->children[i]->height;
        }
    } else if (keyword_is(kind, "TEXT")) {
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
            if (degrees == 90 || degrees == 270) { double s = width; width = height; height = s; }
        }
    } else if (keyword_is(kind, "SEPARATOR")) {
        pv orientation = plist_get(tree, "ORIENTATION");
        double thickness = scale * prop_double(tree, "THICKNESS", 1);
        if (pv_nilp(orientation) || keyword_is(orientation, "HORIZONTAL")) height = thickness;
        else width = thickness;
    } else if (keyword_is(kind, "CIRCULAR-PROGRESS")) {
        width = height = scale * prop_double(tree, "SIZE", 16);
    } else if (keyword_is(kind, "IMAGE") || keyword_is(kind, "ICON")) {
        bool icon = keyword_is(kind, "ICON");
        uint64_t id, packed;
        asset_measure(source, tree, icon ? 2 : 1, &id, &packed);
        node->asset_id = id;
        node->asset_available = packed > 0;
        if (icon) width = height = ceil(scale * prop_double(tree, "SIZE", 16));
        else { width = (double)(packed >> 32); height = (double)(packed & UINT32_MAX); }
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
    struct ui_shape shape;
    double start, end;
    int rotate, tint, markup;
    uint64_t asset;
    char *text, *font;
};

struct ui_plan_hit { char *key, *command, *hover; int x, y, width, height; };

struct ui_builder {
    struct ui_draw *draw;
    size_t draw_count, draw_capacity;
    struct ui_plan_hit *hits;
    size_t hit_count, hit_capacity;
    double scale, size;
    uint32_t color;
};

static struct ui_draw *push_draw(struct ui_builder *builder) {
    if (builder->draw_count == builder->draw_capacity) {
        size_t cap = builder->draw_capacity ? builder->draw_capacity * 2 : 32;
        struct ui_draw *draw = realloc(builder->draw, cap * sizeof(*draw));
        if (!draw) pv_error("Cannot allocate shell draw plan.");
        builder->draw = draw;
        builder->draw_capacity = cap;
    }
    struct ui_draw *entry = &builder->draw[builder->draw_count++];
    memset(entry, 0, sizeof(*entry));
    return entry;
}

static struct ui_plan_hit *push_hit(struct ui_builder *builder) {
    if (builder->hit_count == builder->hit_capacity) {
        size_t cap = builder->hit_capacity ? builder->hit_capacity * 2 : 8;
        struct ui_plan_hit *hits = realloc(builder->hits, cap * sizeof(*hits));
        if (!hits) pv_error("Cannot allocate shell hit plan.");
        builder->hits = hits;
        builder->hit_capacity = cap;
    }
    struct ui_plan_hit *entry = &builder->hits[builder->hit_count++];
    memset(entry, 0, sizeof(*entry));
    return entry;
}

static char *copy_text(const char *text) {
    if (!text) return NULL;
    char *copy = strdup(text);
    if (!copy) pv_error("Cannot allocate shell draw plan.");
    return copy;
}

static void set_clip(struct ui_draw *draw, const struct ui_irect *clip) {
    draw->clip[0] = clip->x; draw->clip[1] = clip->y;
    draw->clip[2] = clip->width; draw->clip[3] = clip->height;
}

static struct ui_irect rounded_rect(struct ui_rect rect) {
    int left = (int)round_value(rect.x), top = (int)round_value(rect.y);
    int w = (int)round_value(rect.x + rect.width) - left;
    int h = (int)round_value(rect.y + rect.height) - top;
    return (struct ui_irect){ left, top, w < 0 ? 0 : w, h < 0 ? 0 : h };
}

static struct ui_irect intersect(struct ui_irect a, struct ui_irect b) {
    int x = a.x > b.x ? a.x : b.x, y = a.y > b.y ? a.y : b.y;
    int r = a.x + a.width < b.x + b.width ? a.x + a.width : b.x + b.width;
    int bot = a.y + a.height < b.y + b.height ? a.y + a.height : b.y + b.height;
    return (struct ui_irect){ x, y, r > x ? r - x : 0, bot > y ? bot - y : 0 };
}

static bool fill_gradient(struct ui_shape *sh, pv background) {
    bool linear = keyword_is(pv_car(background), "LINEAR");
    if (!linear && !keyword_is(pv_car(background), "RADIAL")) return false;
    sh->fill = linear ? 1 : 2;
    pv scan = pv_cdr(background);
    for (int i = 0; i < (linear ? 1 : 4); i++, scan = pv_cdr(scan)) {
        if (!pv_consp(scan)) return false;
        double v = pv_get_double(pv_car(scan));
        sh->geometry[i] = (linear && i == 0) ? (double)(v * ui_pi / 180.0) : v;
    }
    while (pv_consp(scan)) {
        if (sh->stop_count >= UI_SHAPE_STOPS) return false;
        sh->stop_at[sh->stop_count] = pv_get_double(pv_car(scan));
        scan = pv_cdr(scan);
        if (!pv_consp(scan)) return false;
        sh->stop_rgba[sh->stop_count++] = (uint32_t)pv_get_uint(pv_car(scan));
        scan = pv_cdr(scan);
    }
    return true;
}

static void fill_shadows(struct ui_shape *sh, pv shadow, double scale) {
    for (pv entry = shadow; pv_consp(entry) && sh->shadow_count < UI_SHAPE_SHADOWS; entry = pv_cdr(entry)) {
        pv field = pv_car(entry);
        bool inset = false;
        if (pv_consp(field) && keyword_is(pv_car(field), "INSET")) { inset = true; field = pv_cdr(field); }
        double *box = sh->shadow[sh->shadow_count];
        int count = 0;
        for (; count < 4 && pv_consp(field); count++, field = pv_cdr(field))
            box[count] = scale * pv_get_double(pv_car(field));
        if (count < 4 || !pv_consp(field)) break;
        sh->shadow_rgba[sh->shadow_count] = (uint32_t)pv_get_uint(pv_car(field));
        field = pv_cdr(field);
        if (pv_consp(field)) {
            pv mode = pv_car(field);
            if (keyword_is(mode, "INSET") || (!pv_nilp(mode) && !pv_keywordp(mode))) inset = true;
        }
        sh->shadow_inset[sh->shadow_count++] = inset ? 1 : 0;
    }
}

static struct ui_draw *fill_shape(struct ui_builder *builder, double x, double y,
        double width, double height, pv background, pv shadow,
        double radius, double stroke, const struct ui_irect *clip) {
    if (pv_nilp(background) && pv_nilp(shadow)) return NULL;
    struct ui_draw *op = push_draw(builder);
    op->kind = UI_DRAW_SHAPE;
    struct ui_shape *sh = &op->shape;
    sh->x = x; sh->y = y; sh->width = width; sh->height = height;
    sh->radius = radius; sh->stroke = stroke;
    if (pv_consp(background)) {
        if (!fill_gradient(sh, background) || sh->stop_count < 2) { builder->draw_count--; return NULL; }
    } else if (!pv_nilp(background)) {
        sh->rgba = (uint32_t)pv_get_uint(background);
    }
    if (pv_consp(shadow)) fill_shadows(sh, shadow, builder->scale);
    if (!(sh->rgba & 0xff) && !sh->stop_count && !sh->shadow_count) { builder->draw_count--; return NULL; }
    set_clip(op, clip);
    return op;
}

static struct ui_draw *fill_rect(struct ui_builder *builder, struct ui_irect box,
        pv color, pv shadow, double radius, double stroke, const struct ui_irect *clip) {
    return fill_shape(builder, box.x, box.y, box.width, box.height, color, shadow, radius, stroke, clip);
}

static void place_node(struct ui_builder *builder, struct ui_lnode *node,
        struct ui_rect rect, struct ui_irect inherited);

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
    double gap = builder->scale * prop_double(tree, "GAP", keyword_is(node->kind, "BUTTON") ? 4 : 0);
    double grow = 0, occupied = gap * (double)(node->child_count ? node->child_count - 1 : 0);
    for (size_t i = 0; i < node->child_count; i++) {
        struct ui_lnode *c = node->children[i];
        grow += prop_double(c->tree, "GROW", keyword_is(c->kind, "SPACER") ? 1 : 0);
        occupied += horizontal ? c->width : c->height;
    }
    double leftover = inner_main > occupied ? inner_main - occupied : 0;
    pv justify = plist_get(tree, "JUSTIFY");
    double offset = 0;
    if (!(grow > 0)) {
        if (keyword_is(justify, "CENTER")) offset = leftover / 2;
        else if (keyword_is(justify, "END")) offset = leftover;
    }
    double cursor = (horizontal ? x : y) + offset;
    struct ui_irect content_clip = intersect(clip, rounded_rect((struct ui_rect){ x, y, width, height }));
    pv align = plist_get(tree, "ALIGN");
    bool align_center = pv_nilp(align) ? horizontal : keyword_is(align, "CENTER");
    bool align_stretch = keyword_is(align, "STRETCH");
    bool align_end = keyword_is(align, "END");
    for (size_t i = 0; i < node->child_count; i++) {
        struct ui_lnode *child = node->children[i];
        double child_grow = grow > 0 ? prop_double(child->tree, "GROW",
            keyword_is(child->kind, "SPACER") ? 1 : 0) : 0;
        double main = (horizontal ? child->width : child->height) +
            (grow > 0 ? leftover * (child_grow / grow) : 0);
        double child_cross = horizontal ? child->height : child->width;
        double cross = (keyword_is(child->kind, "SEPARATOR") || align_stretch) ? inner_cross
                     : (inner_cross < child_cross ? inner_cross : child_cross);
        double cross_pos = horizontal ? y : x;
        if (align_center) cross_pos += (inner_cross - cross) / 2;
        else if (align_end) cross_pos += inner_cross - cross;
        struct ui_rect box = horizontal
            ? (struct ui_rect){ cursor, cross_pos, main, cross }
            : (struct ui_rect){ cross_pos, cursor, cross, main };
        place_node(builder, child, box, content_clip);
        cursor += main + gap;
    }
}

static void add_hit(struct ui_builder *builder, struct ui_lnode *node, struct ui_irect clip) {
    pv click = plist_get(node->tree, "ON-CLICK");
    pv hover = plist_get(node->tree, "ON-HOVER");
    if (pv_nilp(click) && pv_nilp(hover)) return;
    pv key_val = plist_get(node->tree, "KEY");
    const char *key;
    if (!pv_nilp(key_val)) key = arena_lower(pv_symbol_name(key_val));
    else {
        char buf[32];
        snprintf(buf, sizeof(buf), "node-%d", node->index);
        key = arena_duplicate(buf);
    }
    for (size_t i = 0; i < builder->hit_count; i++)
        if (!strcmp(builder->hits[i].key, key))
            pv_error("Duplicate shell click key \"%s\" within one surface.", key);
    struct ui_plan_hit *hit = push_hit(builder);
    hit->key = copy_text(key);
    hit->command = copy_text(pv_nilp(click) ? "none" : arena_lower(pv_symbol_name(click)));
    hit->hover = pv_nilp(hover) ? NULL : copy_text(arena_lower(pv_symbol_name(hover)));
    hit->x = clip.x; hit->y = clip.y; hit->width = clip.width; hit->height = clip.height;
}

static void push_text(struct ui_builder *builder, int x, int y, const char *text,
        const char *font, double size, double line_height, uint32_t rgba, int rotate,
        int markup, const struct ui_irect *clip) {
    struct ui_draw *op = push_draw(builder);
    op->kind = UI_DRAW_TEXT;
    op->shape.x = x; op->shape.y = y; op->shape.width = size; op->shape.height = line_height;
    op->shape.rgba = rgba;
    op->rotate = rotate; op->markup = markup;
    op->text = copy_text(text ? text : "");
    op->font = copy_text(font ? font : "sans");
    set_clip(op, clip);
}

static void push_arc(struct ui_builder *builder, double cx, double cy, double ring,
        double thickness, double start, double end, uint32_t rgba, const struct ui_irect *clip) {
    struct ui_draw *op = push_draw(builder);
    op->kind = UI_DRAW_ARC;
    op->shape.x = cx; op->shape.y = cy; op->shape.width = ring; op->shape.height = thickness;
    op->shape.rgba = rgba;
    op->start = start; op->end = end;
    set_clip(op, clip);
}

static void place_node(struct ui_builder *builder, struct ui_lnode *node,
        struct ui_rect rect, struct ui_irect inherited) {
    pv tree = node->tree, kind = node->kind;
    struct ui_irect box = rounded_rect(rect);
    struct ui_irect clip = intersect(box, inherited);
    if (keyword_is(kind, "SHAPE")) {
        if (inherited.width > 0 && inherited.height > 0) {
            add_hit(builder, node, clip);
            pv points = plist_get(tree, "POINTS");
            long count = (long)list_length(points);
            if (count >= 6 && !(count % 2) && count <= 2 * UI_SHAPE_POINTS) {
                struct ui_draw *op = fill_shape(builder, rect.x, rect.y, rect.width, rect.height,
                    plist_get(tree, "BACKGROUND"), plist_get(tree, "SHADOW"), 0, 0, &inherited);
                if (op) {
                    double *pts = malloc((size_t)count * sizeof(double));
                    if (!pts) builder->draw_count--;
                    else {
                        long idx = 0;
                        for (pv s = points; pv_consp(s) && idx < count; s = pv_cdr(s))
                            pts[idx++] = builder->scale * pv_get_double(pv_car(s));
                        op->shape.points = pts;
                        op->shape.point_count = count;
                    }
                }
            }
        }
        return;
    }
    if (clip.width <= 0 || clip.height <= 0) return;
    double radius = builder->scale * prop_double(tree, "RADIUS", keyword_is(kind, "PROGRESS") ? 2 : 0);
    double border = builder->scale * prop_double(tree, "BORDER", 0);
    add_hit(builder, node, clip);
    pv shadow = plist_get(tree, "SHADOW");
    fill_rect(builder, box, plist_get(tree, "BACKGROUND"), shadow, radius, 0,
        pv_consp(shadow) ? &inherited : &clip);
    if (border > 0) fill_rect(builder, box, plist_get(tree, "BORDER-COLOR"), pv_nil(), radius, border, &clip);
    if (keyword_is(kind, "ROW") || keyword_is(kind, "COLUMN") || keyword_is(kind, "BUTTON"))
        place_flex(builder, node, rect, clip, !keyword_is(kind, "COLUMN"));
    else if (keyword_is(kind, "STACK")) {
        for (size_t i = 0; i < node->child_count; i++) place_node(builder, node->children[i], rect, clip);
    } else if (keyword_is(kind, "TEXT")) {
        double physical, line_height;
        uint32_t rgba;
        text_style(tree, builder->scale, builder->color, builder->size, &physical, &line_height, &rgba);
        if (physical > 0 && line_height > 0) {
            pv rotate = plist_get(tree, "ROTATE");
            push_text(builder, box.x, box.y, text_value(plist_get(tree, "TEXT")),
                text_value(plist_get(tree, "FONT")), physical, line_height, rgba,
                pv_nilp(rotate) ? 0 : (int)pv_get_int(rotate),
                !pv_nilp(plist_get(tree, "MARKUP")), &clip);
        }
    } else if (keyword_is(kind, "IMAGE")) {
        if (node->asset_available && box.width > 0 && box.height > 0) {
            struct ui_draw *op = push_draw(builder);
            op->kind = UI_DRAW_ASSET; op->asset = node->asset_id;
            op->shape.x = box.x; op->shape.y = box.y;
            op->shape.width = box.width; op->shape.height = box.height;
            set_clip(op, &clip);
        }
    } else if (keyword_is(kind, "ICON")) {
        int px = box.width < box.height ? box.width : box.height;
        if (px > 0) {
            pv color = plist_get(tree, "COLOR");
            if (node->asset_available) {
                struct ui_draw *op = push_draw(builder);
                op->kind = UI_DRAW_ASSET; op->asset = node->asset_id;
                op->shape.x = (int)round_value(box.x + (box.width - px) / 2.0);
                op->shape.y = (int)round_value(box.y + (box.height - px) / 2.0);
                op->shape.width = px; op->shape.height = px;
                op->tint = !pv_nilp(color);
                op->shape.rgba = pv_nilp(color) ? 0 : (uint32_t)pv_get_uint(color);
                set_clip(op, &clip);
            } else {
                push_text(builder, box.x, box.y, text_value(plist_get(tree, "NAME")), "sans",
                    0.75 * box.height, (double)box.height,
                    pv_nilp(color) ? UINT32_MAX : (uint32_t)pv_get_uint(color), 0, 0, &clip);
            }
        }
    } else if (keyword_is(kind, "SEPARATOR")) {
        fill_rect(builder, box, node_color(tree, kind, "COLOR"), pv_nil(), 0, 0, &clip);
    } else if (keyword_is(kind, "PROGRESS")) {
        fill_rect(builder, box, node_color(tree, kind, "TRACK"), pv_nil(), radius, 0, &clip);
        struct ui_irect bar = box;
        bar.width = (int)round_value((double)box.width * prop_double(tree, "VALUE", 0));
        fill_rect(builder, bar, node_color(tree, kind, "COLOR"), pv_nil(), radius, 0, &clip);
    } else if (keyword_is(kind, "CIRCULAR-PROGRESS")) {
        double thickness = builder->scale * prop_double(tree, "THICKNESS", 2);
        double inner = box.width < box.height ? box.width : box.height;
        double ring = (inner - thickness) / 2;
        if (thickness > 0 && ring > 0) {
            double cx = box.x + box.width / 2.0, cy = box.y + box.height / 2.0;
            long double start = -(ui_pi / 2);
            double fraction = prop_double(tree, "VALUE", 0);
            pv track = node_color(tree, kind, "TRACK");
            push_arc(builder, cx, cy, ring, thickness, (double)start, (double)(start + 2 * ui_pi),
                pv_nilp(track) ? UINT32_MAX : (uint32_t)pv_get_uint(track), &clip);
            if (fraction > 0) {
                pv color = node_color(tree, kind, "COLOR");
                push_arc(builder, cx, cy, ring, thickness, (double)start,
                    (double)(start + 2 * ui_pi * (long double)fraction),
                    pv_nilp(color) ? 0 : (uint32_t)pv_get_uint(color), &clip);
            }
        }
    }
}

static void index_tree(struct ui_lnode *node, int *serial) {
    node->index = ++*serial;
    for (size_t i = 0; i < node->child_count; i++) index_tree(node->children[i], serial);
}

static void collect_asset_ids(struct ui_lnode *node, uint64_t *ids, size_t *count, size_t limit) {
    if (node->asset_id) {
        bool seen = false;
        for (size_t i = 0; i < *count; i++) if (ids[i] == node->asset_id) { seen = true; break; }
        if (!seen && *count < limit) ids[(*count)++] = node->asset_id;
    }
    for (size_t i = 0; i < node->child_count; i++) collect_asset_ids(node->children[i], ids, count, limit);
}

struct ui_cached_plan {
    bool used;
    uint64_t touched, id, identity_hash;
    char *identity, *arguments;
    double *measure;
    size_t measure_count, draw_count, hit_count;
    struct ui_draw *draw;
    struct ui_plan_hit *hits;
};

static struct ui_cached_plan plan_cache[UI_PLAN_CACHE];
static size_t plan_cache_count;
static uint64_t next_plan_id, plan_clock, plan_staged;

static uint64_t str_hash64(const char *s) {
    uint64_t h = UINT64_C(14695981039346656037);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        h = (h ^ *p) * UINT64_C(1099511628211);
    return h;
}

static void free_draw(struct ui_draw *draw, size_t count) {
    for (size_t i = 0; i < count; i++) {
        free(draw[i].text); free(draw[i].font); free((void *)draw[i].shape.points);
    }
    free(draw);
}

static void free_hits(struct ui_plan_hit *hits, size_t count) {
    for (size_t i = 0; i < count; i++) {
        free(hits[i].key); free(hits[i].command); free(hits[i].hover);
    }
    free(hits);
}

static void forget_plan(struct ui_cached_plan *entry) {
    free(entry->identity); free(entry->arguments); free(entry->measure);
    free_draw(entry->draw, entry->draw_count);
    free_hits(entry->hits, entry->hit_count);
    memset(entry, 0, sizeof(*entry));
    plan_cache_count--;
}

static struct ui_cached_plan *plan_find_identity(const char *identity, uint64_t hash) {
    for (size_t i = 0; i < UI_PLAN_CACHE; i++)
        if (plan_cache[i].used && plan_cache[i].identity_hash == hash &&
                !strcmp(plan_cache[i].identity, identity))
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
    for (size_t i = 0; i < node->child_count; i++) collect_measurement(node->children[i], out, at);
}

static void store_measurement(struct ui_cached_plan *entry, const double *measure, size_t count) {
    free(entry->measure);
    entry->measure = NULL;
    entry->measure_count = 0;
    if (!count) return;
    entry->measure = malloc(count * 4 * sizeof(double));
    if (!entry->measure) pv_error("Cannot allocate shell plan cache.");
    memcpy(entry->measure, measure, count * 4 * sizeof(double));
    entry->measure_count = count;
}

static struct ui_cached_plan *plan_insert(const char *identity, uint64_t hash, const char *arguments) {
    if (plan_cache_count >= UI_PLAN_CACHE) {
        struct ui_cached_plan *oldest = NULL;
        for (size_t i = 0; i < UI_PLAN_CACHE; i++)
            if (plan_cache[i].used && plan_cache[i].touched <= plan_staged &&
                    (!oldest || plan_cache[i].touched < oldest->touched))
                oldest = &plan_cache[i];
        if (!oldest) return NULL;
        forget_plan(oldest);
    }
    for (size_t i = 0; i < UI_PLAN_CACHE; i++) {
        struct ui_cached_plan *entry = &plan_cache[i];
        if (entry->used) continue;
        memset(entry, 0, sizeof(*entry));
        entry->used = true;
        entry->identity_hash = hash;
        entry->identity = strdup(identity);
        entry->arguments = strdup(arguments);
        if (!entry->identity || !entry->arguments) {
            free(entry->identity); free(entry->arguments);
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

static pv list_append(pv list, pv tail) {
    if (pv_nilp(list)) return tail;
    pv rev = pv_nil();
    for (; pv_consp(list); list = pv_cdr(list)) rev = pv_cons(pv_car(list), rev);
    pv out = tail;
    for (; pv_consp(rev); rev = pv_cdr(rev)) out = pv_cons(pv_car(rev), out);
    return out;
}

static int64_t follow_position(int64_t pos, int64_t size, int64_t vstart, int64_t vsize) {
    int64_t end = vstart + vsize;
    if (pos >= end) return end - (size < vsize ? size : vsize);
    if (pos + size <= vstart) return vstart;
    return pos;
}

static inline bool signed32(int64_t v) { return v >= INT32_MIN && v <= INT32_MAX; }

static bool keyword_in(pv list, const char *name) {
    for (pv tail = list; pv_consp(tail); tail = pv_cdr(tail))
        if (keyword_is(pv_car(tail), name)) return true;
    return false;
}

struct ui_area { pv plist; char *name; int64_t x, y, width, height; };
struct ui_stack { pv name; char *output; int64_t offset; };

static void reserve_area(struct ui_area *area, pv anchors, int64_t amount) {
    bool top = keyword_in(anchors, "TOP"), right = keyword_in(anchors, "RIGHT");
    bool bottom = keyword_in(anchors, "BOTTOM"), left = keyword_in(anchors, "LEFT");
    if (top && !bottom && left == right) {
        int64_t d = amount < area->height ? amount : area->height;
        area->y += d; area->height -= d;
    } else if (bottom && !top && left == right) {
        area->height -= amount < area->height ? amount : area->height;
    } else if (left && !right && top == bottom) {
        int64_t d = amount < area->width ? amount : area->width;
        area->x += d; area->width -= d;
    } else if (right && !left && top == bottom) {
        area->width -= amount < area->width ? amount : area->width;
    }
}

static pv ui_resolve(int argc, pv *argv) {
    arena_reset();
    pv declarations = argv[0], outputs = argv[1], workareas = argv[2];
    pv viewport = argc > 3 ? argv[3] : pv_nil();
    check_list(declarations, 64, "Shell declarations");
    check_list(outputs, 64, "Shell outputs");

    size_t area_count = list_length(workareas), area_index = 0;
    struct ui_area *areas = area_count ? arena_alloc(area_count * sizeof(*areas)) : NULL;
    for (pv tail = workareas; pv_consp(tail); tail = pv_cdr(tail)) {
        struct ui_area *a = &areas[area_index++];
        a->plist = pv_car(tail);
        a->name = arena_duplicate(text_value(plist_get(a->plist, "NAME")));
        a->x = pv_get_int(plist_get(a->plist, "X"));
        a->y = pv_get_int(plist_get(a->plist, "Y"));
        a->width = pv_get_int(plist_get(a->plist, "WIDTH"));
        a->height = pv_get_int(plist_get(a->plist, "HEIGHT"));
    }

    struct ui_stack stacks[UI_MAX_PLANS];
    pv plans[UI_MAX_PLANS];
    const char *seen[UI_MAX_PLANS];
    size_t stack_count = 0, plan_count = 0, seen_count = 0;
    int64_t pixels = 0;

    for (pv tail = declarations; pv_consp(tail); tail = pv_cdr(tail)) {
        pv declaration = pv_car(tail);
        struct ui_source source = {
            .owner = text_value(plist_get(declaration, "OWNER")),
            .directory = text_value(plist_get(declaration, "DIRECTORY")),
            .loader = true
        };
        if (!source.owner || !*source.owner || strlen(source.owner) > 65536)
            pv_error("Expected a bounded UI string without NUL characters.");
        pv source_value = plist_get(declaration, "SOURCE-ID");
        if (!pv_intp(source_value) || pv_get_int(source_value) < 0)
            pv_error("Invalid shell source identity.");
        source.source_id = pv_get_uint(source_value);
        pv name = plist_get(declaration, "NAME");
        if (pv_nilp(name) || !pv_keywordp(name)) pv_error("UI names and commands must be keywords.");
        const char *name_text = pv_symbol_name(name);
        if (!name_text || !*name_text || strlen(name_text) > 128)
            pv_error("Expected a bounded UI string without NUL characters.");
        size_t id_len = strlen(source.owner) + strlen(name_text) + 2;
        char *identity = arena_alloc(id_len);
        snprintf(identity, id_len, "%s%c%s", source.owner, 0x1f, name_text);
        for (size_t i = 0; i < seen_count; i++)
            if (!strcmp(seen[i], identity)) print_error_value("Duplicate owned shell surface %s.", name);
        if (seen_count < UI_MAX_PLANS) seen[seen_count++] = identity;
        if (pv_nilp(plist_get(declaration, "VISIBLE"))) continue;

        pv declared_output = plist_get(declaration, "OUTPUT");
        pv placement = plist_get(declaration, "PLACEMENT");
        pv anchors = plist_get(declaration, "ANCHORS");
        pv margin = plist_get(declaration, "MARGIN");
        pv color = plist_get(declaration, "COLOR");
        pv font_size = plist_get(declaration, "FONT-SIZE");
        pv declared_width = plist_get(declaration, "WIDTH");
        pv declared_height = plist_get(declaration, "HEIGHT");
        pv stack_value = plist_get(declaration, "STACK");
        pv background = plist_get(declaration, "BACKGROUND");
        pv blur = plist_get(declaration, "BLUR");
        pv radius = plist_get(declaration, "RADIUS");
        pv fill = plist_get(declaration, "FILL");
        pv border = plist_get(declaration, "BORDER");
        pv shadow = plist_get(declaration, "SHADOW");
        pv opacity = plist_get(declaration, "OPACITY");
        pv motion = plist_get(declaration, "MOTION");
        pv attach_axes = plist_get(declaration, "ATTACH-AXES");
        if (pv_nilp(attach_axes)) attach_axes = pv_list(2, pv_keyword("X"), pv_keyword("Y"));
        bool slide = !pv_nilp(plist_get(declaration, "SLIDE")) || keyword_is(placement, "FOLLOW");
        double excl_zone = prop_double(declaration, "EXCLUSIVE-ZONE", 0);

        for (pv otail = outputs; pv_consp(otail); otail = pv_cdr(otail)) {
            pv output = pv_car(otail);
            const char *output_text = text_value(plist_get(output, "NAME"));
            if (!output_text) pv_error("Shell outputs need names.");
            if (!pv_nilp(declared_output)) {
                const char *wanted = text_value(declared_output);
                if (!wanted || strcmp(wanted, output_text)) continue;
            }
            pv scale_val = plist_get(output, "SCALE-120");
            double scale = (pv_nilp(scale_val) ? 120.0 : (double)pv_get_int(scale_val)) / 120.0;
            if (!(scale > 0)) pv_error("Shell output scale must be positive.");
            pv view = pv_nil();
            if (!pv_nilp(viewport)) {
                const char *vo = text_value(plist_get(viewport, "OUTPUT"));
                if (vo && !strcmp(vo, output_text)) view = viewport;
            }
            pv base = (keyword_is(placement, "VIEW") && !pv_nilp(view)) ? view : output;
            check_list(anchors, 4, "Shell anchors");
            int64_t margin_px[4] = { 0, 0, 0, 0 };
            int mi = 0;
            for (pv mt = margin; pv_consp(mt) && mi < 4; mt = pv_cdr(mt))
                margin_px[mi++] = (int64_t)round_value(pv_get_double(pv_car(mt)) * scale);
            int64_t ow = pv_get_int(plist_get(base, "WIDTH"));
            int64_t oh = pv_get_int(plist_get(base, "HEIGHT"));

            struct ui_lnode measured = { .tree = plist_get(declaration, "TREE") };
            uint32_t base_color = pv_nilp(color) ? UINT32_MAX : (uint32_t)pv_get_uint(color);
            double base_fsize = pv_nilp(font_size) ? 13.0 : pv_get_double(font_size);
            measure_node(&measured, &source, scale, base_color, base_fsize);

            bool a_left = keyword_in(anchors, "LEFT"), a_right = keyword_in(anchors, "RIGHT");
            bool a_top = keyword_in(anchors, "TOP"), a_bottom = keyword_in(anchors, "BOTTOM");
            int64_t width = (a_left && a_right) ? (ow - margin_px[1] - margin_px[3])
                : (!pv_nilp(declared_width) && pv_get_double(declared_width) > 0)
                  ? (int64_t)round_value(scale * pv_get_double(declared_width))
                  : (int64_t)ceil(measured.width);
            if (width < 1) width = 1;
            int64_t height = (a_top && a_bottom) ? (oh - margin_px[0] - margin_px[2])
                : (!pv_nilp(declared_height) && pv_get_double(declared_height) > 0)
                  ? (int64_t)round_value(scale * pv_get_double(declared_height))
                  : (int64_t)ceil(measured.height);
            if (height < 1) height = 1;

            int64_t x = pv_get_int(plist_get(base, "X")) +
                (a_left ? margin_px[3] : a_right ? (ow - width - margin_px[1]) : (ow - width) / 2);
            int64_t stacked = 0;
            if (!pv_nilp(stack_value)) {
                for (size_t i = stack_count; i > 0; i--)
                    if (pv_eq_keyword(stacks[i - 1].name, pv_symbol_name(stack_value)) &&
                            !strcmp(stacks[i - 1].output, output_text)) {
                        stacked = stacks[i - 1].offset; break;
                    }
            }
            int64_t y = pv_get_int(plist_get(base, "Y")) + stacked +
                (a_top ? margin_px[0] : a_bottom ? (oh - height - margin_px[2]) : (oh - height) / 2);
            if (keyword_is(placement, "FOLLOW") && !pv_nilp(view)) {
                x = follow_position(x, width, pv_get_int(plist_get(view, "X")), pv_get_int(plist_get(view, "WIDTH")));
                y = follow_position(y, height, pv_get_int(plist_get(view, "Y")), pv_get_int(plist_get(view, "HEIGHT")));
            }
            struct ui_area *area = NULL;
            for (size_t i = 0; i < area_count; i++)
                if (areas[i].name && !strcmp(areas[i].name, output_text)) { area = &areas[i]; break; }
            if (!signed32(x) || !signed32(y) || !signed32(width) || !signed32(height) ||
                    width * height > UI_MAX_SURFACE_BYTES)
                pv_error("Shell surface exceeds its physical canvas budget.");
            if (!pv_nilp(stack_value) && stack_count < UI_MAX_PLANS) {
                stacks[stack_count++] = (struct ui_stack){
                    stack_value, arena_duplicate(output_text), stacked + height + (int64_t)round_value(8 * scale)
                };
            }

            pv trail = pv_nil(), backdrop = pv_nil(), shader_inputs = pv_nil();
            bool is_trail = pv_consp(background) && keyword_is(pv_car(background), "TRAIL");
            if (is_trail) {
                pv opt = pv_cdr(background);
                pv life = plist_get(opt, "LIFE"), steps = plist_get(opt, "STEPS");
                pv cval = plist_get(opt, "COLOR"), fps = plist_get(opt, "FPS"), idle = plist_get(opt, "IDLE");
                trail = pv_list(12,
                    pv_keyword("CELL"), pv_double(pv_get_double(plist_get(opt, "CELL")) * scale),
                    pv_keyword("LIFE"), life ? life : pv_double(0),
                    pv_keyword("STEPS"), steps ? steps : pv_int(4),
                    pv_keyword("COLOR"), cval ? cval : pv_uint(0xb8e0ffffu),
                    pv_keyword("FPS"), fps ? fps : pv_double(0),
                    pv_keyword("IDLE"), idle ? idle : pv_double(0));
            } else if (pv_consp(background)) {
                bool image = keyword_is(pv_car(background), "IMAGE");
                pv given = pv_cdr(pv_cdr(background));
                pv fps = plist_get(given, "FPS"), idle = plist_get(given, "IDLE"), glsl = plist_get(given, "GLSL");
                pv opt = image ? given : pv_list(6, pv_keyword("FPS"), fps ? fps : pv_double(0),
                    pv_keyword("IDLE"), idle ? idle : pv_double(0), pv_keyword("GLSL"), glsl ? glsl : pv_nil());
                pv decl_tree = list_append(pv_list(8,
                    pv_keyword("KIND"), pv_keyword(image ? "BACKDROP" : "SHADER"),
                    pv_keyword("SRC"), pv_car(pv_cdr(background)),
                    pv_keyword("WIDTH"), pv_int(width), pv_keyword("HEIGHT"), pv_int(height)), opt);
                uint64_t id, packed;
                asset_measure(&source, decl_tree, image ? 3 : 4, &id, &packed);
                backdrop = pv_list(3, pv_uint(id), fps ? fps : pv_double(0), idle ? idle : pv_double(0));
                if (!image) {
                    pv reach = plist_get(given, "REACH");
                    shader_inputs = pv_list(12,
                        pv_keyword("OPAQUE"), plist_get(given, "OPAQUE"),
                        pv_keyword("DATA"), plist_get(given, "DATA"),
                        pv_keyword("WINDOWS"), plist_get(given, "WINDOWS"),
                        pv_keyword("CLOCK"), plist_get(given, "CLOCK"),
                        pv_keyword("UNTIL"), plist_get(given, "UNTIL"),
                        pv_keyword("REACH"), pv_nilp(reach) ? pv_nil() : pv_double(pv_get_double(reach) * scale));
                }
            }
            pv draw_bg = (is_trail || !pv_nilp(backdrop)) ? pv_nil() : background;
            char *id_text = printed(pv_list(5, pv_string(source.owner, strlen(source.owner)),
                name, pv_string(output_text, strlen(output_text)), backdrop, trail));
            char *arg_text = printed(pv_list(7, measured.tree, pv_int(width), pv_int(height),
                pv_double(scale), draw_bg, color, font_size));
            size_t nodes = node_total(&measured), measure_at = 0;
            double *measure = arena_alloc(nodes * 4 * sizeof(double));
            collect_measurement(&measured, measure, &measure_at);
            uint64_t id_hash = str_hash64(id_text);
            struct ui_cached_plan *entry = plan_find_identity(id_text, id_hash);
            bool reuse = entry && !strcmp(entry->arguments, arg_text) && entry->measure &&
                entry->measure_count == nodes && !memcmp(entry->measure, measure, nodes * 4 * sizeof(double));
            if (entry && !reuse) {
                free(entry->arguments);
                entry->arguments = strdup(arg_text);
                if (!entry->arguments) pv_error("Cannot allocate shell plan cache.");
                free_draw(entry->draw, entry->draw_count);
                free_hits(entry->hits, entry->hit_count);
                entry->draw = NULL; entry->hits = NULL; entry->draw_count = entry->hit_count = 0;
                entry->id = ++next_plan_id;
                store_measurement(entry, measure, nodes);
            } else if (!entry) {
                entry = plan_insert(id_text, id_hash, arg_text);
                if (!entry) {
                    free(id_text); free(arg_text);
                    pv_error("More than %d shell surface plans changed before one was presented.", (int)UI_PLAN_CACHE);
                }
                entry->id = ++next_plan_id;
                store_measurement(entry, measure, nodes);
            }
            entry->touched = ++plan_clock;
            if (!reuse || !entry->draw) {
                struct ui_builder builder = { .scale = scale, .size = base_fsize, .color = base_color };
                int serial = 0;
                index_tree(&measured, &serial);
                struct ui_irect canvas = { 0, 0, (int)width, (int)height };
                fill_rect(&builder, canvas, draw_bg, pv_nil(), 0, 0, &canvas);
                place_node(&builder, &measured, (struct ui_rect){ 0, 0, (double)width, (double)height }, canvas);
                entry->draw = builder.draw; entry->draw_count = builder.draw_count;
                entry->hits = builder.hits; entry->hit_count = builder.hit_count;
            }
            free(id_text); free(arg_text);
            if (entry->draw_count) pixels += width * height;
            if (plan_count >= UI_MAX_PLANS || pixels > UI_MAX_TOTAL_BYTES)
                pv_error("Shell surface set exceeds its canvas budget.");

            uint64_t asset_ids[512];
            size_t asset_count = 0;
            collect_asset_ids(&measured, asset_ids, &asset_count, 512);
            pv assets = pv_nilp(backdrop) ? pv_nil() : pv_list(1, pv_car(backdrop));
            for (size_t i = asset_count; i > 0; i--) assets = pv_cons(pv_uint(asset_ids[i - 1]), assets);
            pv blur_val = pv_nilp(blur) ? pv_nil() : pv_int((int64_t)round_value(scale * pv_get_double(blur)));

            pv keys[28], vals[28];
            int k = 0;
            keys[k] = pv_keyword("OWNER"); vals[k++] = pv_string(source.owner, strlen(source.owner));
            keys[k] = pv_keyword("SOURCE-ID"); vals[k++] = pv_uint(source.source_id);
            keys[k] = pv_keyword("NAME"); vals[k++] = name;
            keys[k] = pv_keyword("OUTPUT"); vals[k++] = pv_string(output_text, strlen(output_text));
            keys[k] = pv_keyword("X"); vals[k++] = pv_int(x);
            keys[k] = pv_keyword("Y"); vals[k++] = pv_int(y);
            keys[k] = pv_keyword("WIDTH"); vals[k++] = pv_int(width);
            keys[k] = pv_keyword("HEIGHT"); vals[k++] = pv_int(height);
            keys[k] = pv_keyword("LAYER"); vals[k++] = plist_get(declaration, "LAYER");
            keys[k] = pv_keyword("CLICK-THROUGH"); vals[k++] = pv_bool(!pv_nilp(plist_get(declaration, "CLICK-THROUGH")));
            keys[k] = pv_keyword("SLIDE"); vals[k++] = pv_bool(slide);
            keys[k] = pv_keyword("ATTACH"); vals[k++] = plist_get(declaration, "ATTACH");
            keys[k] = pv_keyword("ATTACH-AXES"); vals[k++] = attach_axes;
            keys[k] = pv_keyword("BLUR"); vals[k++] = blur_val;
            keys[k] = pv_keyword("PLAN-ID"); vals[k++] = pv_uint(entry->id);
            if (!pv_nilp(assets)) { keys[k] = pv_keyword("ASSETS"); vals[k++] = assets; }
            if (!pv_nilp(backdrop)) { keys[k] = pv_keyword("BACKDROP"); vals[k++] = backdrop; }
            if (!pv_nilp(shader_inputs)) { keys[k] = pv_keyword("SHADER-INPUTS"); vals[k++] = shader_inputs; }
            if (!pv_nilp(trail)) { keys[k] = pv_keyword("TRAIL"); vals[k++] = trail; }
            double rad_px = pv_nilp(radius) ? 0.0 : scale * pv_get_double(radius);
            if (rad_px > 0.0) { keys[k] = pv_keyword("RADIUS"); vals[k++] = pv_double(rad_px); }
            if (!pv_nilp(fill)) { keys[k] = pv_keyword("FILL"); vals[k++] = fill; }
            if (pv_consp(border)) {
                pv bw = pv_double(scale * pv_get_double(plist_get(border, "WIDTH")));
                pv bc = plist_get(border, "COLOR");
                keys[k] = pv_keyword("BORDER");
                vals[k++] = pv_list(4, pv_keyword("WIDTH"), bw, pv_keyword("COLOR"), bc);
            }
            if (!pv_nilp(shadow)) {
                if (pv_consp(shadow)) {
                    pv sr = pv_double(scale * pv_get_double(plist_get(shadow, "RANGE")));
                    pv sc = plist_get(shadow, "COLOR");
                    pv sp = plist_get(shadow, "POWER");
                    keys[k] = pv_keyword("SHADOW");
                    vals[k++] = pv_list(6, pv_keyword("RANGE"), sr, pv_keyword("COLOR"), sc, pv_keyword("POWER"), sp);
                } else {
                    keys[k] = pv_keyword("SHADOW"); vals[k++] = shadow;
                }
            }
            if (!pv_nilp(opacity)) { keys[k] = pv_keyword("OPACITY"); vals[k++] = opacity; }
            if (pv_consp(motion)) { keys[k] = pv_keyword("MOTION"); vals[k++] = motion; }
            pv plan = pv_nil();
            for (int i = k - 1; i >= 0; i--) { plan = pv_cons(vals[i], plan); plan = pv_cons(keys[i], plan); }
            plans[plan_count++] = plan;
            if (area && excl_zone > 0) reserve_area(area, anchors, (int64_t)round_value(scale * excl_zone));
        }
    }

    pv plan_list = pv_nil();
    for (size_t i = plan_count; i > 0; i--) plan_list = pv_cons(plans[i - 1], plan_list);
    pv area_list = pv_nil();
    for (size_t i = area_count; i > 0; i--) {
        struct ui_area *a = &areas[i - 1];
        pv rev = pv_nil();
        for (pv t = a->plist; pv_consp(t); ) {
            pv key = pv_car(t), rest = pv_cdr(t);
            if (!pv_consp(rest)) break;
            pv val = pv_car(rest);
            if (pv_eq_keyword(key, "X")) val = pv_int(a->x);
            else if (pv_eq_keyword(key, "Y")) val = pv_int(a->y);
            else if (pv_eq_keyword(key, "WIDTH")) val = pv_int(a->width);
            else if (pv_eq_keyword(key, "HEIGHT")) val = pv_int(a->height);
            rev = pv_cons(val, pv_cons(key, rev));
            t = pv_cdr(rest);
        }
        area_list = pv_cons(pv_nreverse(rev), area_list);
    }
    arena_reset();
    return pv_cons(plan_list, pv_cons(area_list, pv_nil()));
}

static int32_t layer_index(pv layer) {
    if (keyword_is(layer, "BACKGROUND")) return 0;
    if (keyword_is(layer, "BOTTOM")) return 1;
    if (keyword_is(layer, "TOP")) return 2;
    if (keyword_is(layer, "OVERLAY")) return 3;
    if (keyword_is(layer, "SCREENSHOT")) return UI_LAYER_SCREENSHOT;
    pv_error("Unsupported shell layer.");
}

#define STAGE_FAILED(...) do { snprintf(message, size, __VA_ARGS__); return false; } while (0)

static bool stage_surface(pv plan, const char **failed_owner, char *message, size_t size) {
    const char *owner = text_value(plist_get(plan, "OWNER"));
    *failed_owner = owner;
    const char *output = text_value(plist_get(plan, "OUTPUT"));
    const char *symbol = pv_symbol_name(plist_get(plan, "NAME"));
    char name_text[256];
    if (symbol && strlen(symbol) >= sizeof(name_text))
        STAGE_FAILED("Cannot prepare a shell surface of %s: its name is too long.", owner ? owner : "");
    to_lower_copy(name_text, sizeof(name_text), symbol);
    uint64_t source_id = pv_get_uint(plist_get(plan, "SOURCE-ID"));
    uint64_t plan_id = pv_get_uint(plist_get(plan, "PLAN-ID"));
    pv blur = plist_get(plan, "BLUR"), attach = plist_get(plan, "ATTACH");
    pv axes = plist_get(plan, "ATTACH-AXES");
    int axes_bits = (keyword_in(axes, "X") ? 1 : 0) | (keyword_in(axes, "Y") ? 2 : 0);
    struct ui_cached_plan *entry = plan_find_id(plan_id);
    int status = tomoe_present_ui_surface(ui_server, owner, source_id, name_text,
        output ? output : "", plan_id,
        (int)pv_get_int(plist_get(plan, "X")), (int)pv_get_int(plist_get(plan, "Y")),
        (int)pv_get_int(plist_get(plan, "WIDTH")), (int)pv_get_int(plist_get(plan, "HEIGHT")),
        layer_index(plist_get(plan, "LAYER")),
        !pv_nilp(plist_get(plan, "CLICK-THROUGH")), !pv_nilp(plist_get(plan, "SLIDE")),
        pv_nilp(blur) ? -1 : (int)pv_get_int(blur),
        pv_nilp(attach) ? 0 : (uint32_t)pv_get_uint(attach),
        axes_bits, entry && entry->draw_count);
    if (status != 1 && status != 2)
        STAGE_FAILED("Cannot prepare shell surface %s of %s.", name_text, owner ? owner : "");
    pv inputs = plist_get(plan, "SHADER-INPUTS");
    if (pv_consp(inputs)) {
        double data[192];
        uint32_t windows[8];
        int dc = 0, wc = 0;
        for (pv t = plist_get(inputs, "DATA"); pv_consp(t) && dc < 192; t = pv_cdr(t))
            data[dc++] = pv_get_double(pv_car(t));
        for (pv t = plist_get(inputs, "WINDOWS"); pv_consp(t) && wc < 8; t = pv_cdr(t))
            windows[wc++] = (uint32_t)pv_get_uint(pv_car(t));
        pv clk = plist_get(inputs, "CLOCK"), until = plist_get(inputs, "UNTIL"), reach = plist_get(inputs, "REACH");
        if (!tomoe_present_ui_shader_inputs(ui_server, data, dc, windows, wc,
                !pv_nilp(clk), pv_nilp(clk) ? 0 : pv_get_double(clk),
                pv_nilp(until) ? -1 : pv_get_double(until),
                pv_nilp(reach) ? 0 : pv_get_double(reach),
                !pv_nilp(plist_get(inputs, "OPAQUE"))))
            STAGE_FAILED("Cannot prepare the shader inputs of surface %s of %s.", name_text, owner ? owner : "");
    }
    struct ui_chrome chrome = { .opacity = 1.0 };
    pv ch_rad = plist_get(plan, "RADIUS");
    if (!pv_nilp(ch_rad)) chrome.radius = pv_get_double(ch_rad);
    pv ch_fill = plist_get(plan, "FILL");
    if (!pv_nilp(ch_fill)) chrome.fill_rgba = (uint32_t)pv_get_uint(ch_fill);
    pv ch_border = plist_get(plan, "BORDER");
    if (pv_consp(ch_border)) {
        chrome.border_width = pv_get_double(plist_get(ch_border, "WIDTH"));
        chrome.border_rgba = (uint32_t)pv_get_uint(plist_get(ch_border, "COLOR"));
    }
    pv ch_shadow = plist_get(plan, "SHADOW");
    if (!pv_nilp(ch_shadow)) {
        if (pv_consp(ch_shadow)) {
            chrome.shadow_range = pv_get_double(plist_get(ch_shadow, "RANGE"));
            chrome.shadow_rgba = (uint32_t)pv_get_uint(plist_get(ch_shadow, "COLOR"));
            chrome.shadow_power = pv_get_double(plist_get(ch_shadow, "POWER"));
        } else {
            chrome.shadow_default = true;
        }
    }
    pv ch_opacity = plist_get(plan, "OPACITY");
    if (!pv_nilp(ch_opacity)) chrome.opacity = pv_get_double(ch_opacity);
    pv ch_motion = plist_get(plan, "MOTION");
    if (pv_consp(ch_motion)) {
        chrome.has_motion = true;
        pv mk = plist_get(ch_motion, "KIND");
        if (keyword_is(mk, "SPRING")) {
            chrome.motion_kind = ANIMATION_SPRING;
            chrome.motion_damping = pv_get_double(plist_get(ch_motion, "DAMPING-RATIO"));
            chrome.motion_stiffness = pv_get_double(plist_get(ch_motion, "STIFFNESS"));
            chrome.motion_epsilon = pv_get_double(plist_get(ch_motion, "EPSILON"));
            chrome.motion_launch = pv_get_double(plist_get(ch_motion, "LAUNCH"));
        } else if (keyword_is(mk, "EASE")) {
            chrome.motion_kind = ANIMATION_EASE;
            chrome.motion_duration_ms = (int)pv_get_int(plist_get(ch_motion, "DURATION-MS"));
            pv mc = plist_get(ch_motion, "CURVE");
            chrome.motion_curve = keyword_is(mc, "LINEAR") ? 0 :
                keyword_is(mc, "EASE-OUT-QUAD") ? 1 :
                keyword_is(mc, "EASE-OUT-EXPO") ? 3 : 2;
        } else {
            chrome.motion_kind = ANIMATION_OFF;
        }
    }
    if (!tomoe_present_ui_chrome(ui_server, &chrome))
        STAGE_FAILED("Cannot prepare chrome of surface %s of %s.", name_text, owner ? owner : "");
    if (status != 1) return true;
    if (!entry) STAGE_FAILED("Cannot prepare retained shell rendering: surface %s of %s has no resolved plan %llu.",
        name_text, owner ? owner : "", (unsigned long long)plan_id);
    for (pv a = plist_get(plan, "ASSETS"); pv_consp(a); a = pv_cdr(a))
        if (!tomoe_present_ui_asset_ref(ui_server, pv_get_uint(pv_car(a))))
            STAGE_FAILED("Cannot prepare retained shell rendering: surface %s of %s lost asset %llu.",
                name_text, owner ? owner : "", (unsigned long long)pv_get_uint(pv_car(a)));
    pv backdrop = plist_get(plan, "BACKDROP");
    if (pv_consp(backdrop)) {
        pv id = pv_car(backdrop);
        if (!pv_nilp(id) && !tomoe_present_ui_backdrop(ui_server, pv_get_uint(id),
                pv_get_double(pv_car(pv_cdr(backdrop))),
                pv_get_double(pv_car(pv_cdr(pv_cdr(backdrop))))))
            STAGE_FAILED("Cannot prepare retained shell rendering: surface %s of %s cannot take backdrop %llu.",
                name_text, owner ? owner : "", (unsigned long long)pv_get_uint(id));
    }
    pv trail = plist_get(plan, "TRAIL");
    if (pv_consp(trail)) {
        pv idle = plist_get(trail, "IDLE");
        if (!tomoe_present_ui_trail(ui_server, pv_get_double(plist_get(trail, "CELL")),
                pv_get_double(plist_get(trail, "LIFE")), (int)pv_get_int(plist_get(trail, "STEPS")),
                (uint32_t)pv_get_uint(plist_get(trail, "COLOR")), pv_get_double(plist_get(trail, "FPS")),
                pv_nilp(idle) ? 0 : pv_get_double(idle)))
            STAGE_FAILED("Cannot prepare retained shell rendering: surface %s of %s cannot take its trail.",
                name_text, owner ? owner : "");
    }
    for (size_t i = 0; i < entry->draw_count; i++) {
        struct ui_draw *op = &entry->draw[i];
        if (!tomoe_present_ui_clip(ui_server, op->clip[0], op->clip[1], op->clip[2], op->clip[3]))
            STAGE_FAILED("Cannot prepare retained shell rendering: surface %s of %s cannot clip draw %zu.",
                name_text, owner ? owner : "", i);
        int ok = 0;
        if (op->kind == UI_DRAW_SHAPE) ok = tomoe_present_ui_shape(ui_server, &op->shape);
        else if (op->kind == UI_DRAW_TEXT)
            ok = tomoe_present_ui_text(ui_server, op->shape.x, op->shape.y, op->text, op->font,
                op->shape.width, op->shape.height, op->shape.rgba, op->rotate, op->markup);
        else if (op->kind == UI_DRAW_ASSET)
            ok = tomoe_present_ui_asset(ui_server, op->asset, op->shape.x, op->shape.y,
                op->shape.width, op->shape.height, op->tint, op->shape.rgba);
        else if (op->kind == UI_DRAW_ARC)
            ok = tomoe_present_ui_arc(ui_server, op->shape.x, op->shape.y, op->shape.width,
                op->shape.height, op->start, op->end, op->shape.rgba);
        if (!ok) STAGE_FAILED("Cannot prepare retained shell rendering: surface %s of %s cannot take draw %zu of kind %d.",
            name_text, owner ? owner : "", i, (int)op->kind);
    }
    for (size_t i = 0; i < entry->hit_count; i++) {
        struct ui_plan_hit *h = &entry->hits[i];
        if (!tomoe_present_ui_hit(ui_server, h->key, h->command, h->hover ? h->hover : "",
                h->x, h->y, h->width, h->height))
            STAGE_FAILED("Cannot prepare retained shell rendering: surface %s of %s cannot take hit %zu.",
                name_text, owner ? owner : "", i);
    }
    if (!tomoe_present_ui_end(ui_server))
        STAGE_FAILED("Cannot prepare retained shell rendering: surface %s of %s cannot finish.",
            name_text, owner ? owner : "");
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
        char name[256];
        to_lower_copy(name, sizeof(name), pv_symbol_name(plist_get(plan, "NAME")));
        const char *output = text_value(plist_get(plan, "OUTPUT"));
        tomoe_present_ui_cancel(ui_server, owner ? owner : "", name, output ? output : "");
        failures = pv_cons(pv_list(2, pv_cstring(owner ? owner : ""), pv_cstring(message)), failures);
    }
    plan_staged = plan_clock;
    return pv_nreverse(failures);
}

static pv ui_shell_viewport(int argc, pv *argv) {
    pv outputs = argv[0], focal = pv_nil();
    for (pv tail = argv[1]; pv_consp(tail); tail = pv_cdr(tail)) {
        pv entry = pv_car(tail);
        if (pv_consp(entry) && keyword_is(pv_car(entry), "FOCAL-FRAME")) { focal = pv_cdr(entry); break; }
    }
    const char *focal_output = pv_consp(focal) ? text_value(plist_get(focal, "OUTPUT")) : NULL;
    if (!focal_output) return pv_nil();
    static const char *edges[] = { "LEFT", "TOP", "WIDTH", "HEIGHT" };
    int64_t ev[4];
    for (int i = 0; i < 4; i++) {
        pv v = plist_get(focal, edges[i]);
        if (pv_nilp(v) || !pv_intp(v) || !signed32(ev[i] = pv_get_int(v))) return pv_nil();
    }
    for (pv tail = outputs; pv_consp(tail); tail = pv_cdr(tail)) {
        pv o = pv_car(tail);
        const char *name = text_value(plist_get(o, "NAME"));
        if (!name || strcmp(name, focal_output)) continue;
        pv sv = plist_get(o, "SCALE-120");
        double scale = pv_nilp(sv) ? 1 : (double)pv_get_int(sv) / 120.0;
        int64_t x = pv_get_int(plist_get(o, "X")) + (int64_t)round_value(scale * (double)ev[0]);
        int64_t y = pv_get_int(plist_get(o, "Y")) + (int64_t)round_value(scale * (double)ev[1]);
        int64_t w = (int64_t)round_value(scale * (double)ev[2]);
        int64_t h = (int64_t)round_value(scale * (double)ev[3]);
        return pv_list(10, pv_keyword("OUTPUT"), pv_string(name, strlen(name)),
            pv_keyword("X"), pv_int(x), pv_keyword("Y"), pv_int(y),
            pv_keyword("WIDTH"), pv_int(w < 1 ? 1 : w), pv_keyword("HEIGHT"), pv_int(h < 1 ? 1 : h));
    }
    return pv_nil();
}

static pv ui_asset_load(int argc, pv *argv) {
    const char *path = text_value(argv[3]), *name = text_value(argv[4]);
    return pv_uint(tomoe_ui_asset_load(ui_server, text_value(argv[0]), pv_get_uint(argv[1]),
        (int)pv_get_int(argv[2]), path ? path : "", name ? name : ""));
}

static pv ui_asset_size(int argc, pv *argv) { return pv_uint(tomoe_ui_asset_size(ui_server, pv_get_uint(argv[0]))); }
static pv ui_assets_discard(int argc, pv *argv) { tomoe_ui_assets_discard(ui_server); return pv_nil(); }

static pv ui_stats(int argc, pv *argv) {
    const char *text = tomoe_ui_stats(ui_server);
    if (!text) pv_error("Cannot serialize shell statistics.");
    return pv_read(text, strlen(text));
}

void ui_layout_register_primitives(struct tomoe *server) {
    ui_server = server;
    prim_define("%ui-resolve", ui_resolve, 3, 4);
    prim_define("%ui-stage", ui_stage, 1, 1);
    prim_define("%ui-shell-viewport", ui_shell_viewport, 2, 2);
    prim_define("%ui-asset-load", ui_asset_load, 5, 5);
    prim_define("%ui-asset-size", ui_asset_size, 1, 1);
    prim_define("%ui-assets-discard", ui_assets_discard, 0, 0);
    prim_define("%ui-stats", ui_stats, 0, 0);
    cursor_effects_register_primitives(server);
}
