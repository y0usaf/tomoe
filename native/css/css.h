#ifndef TOMOE_CSS_H
#define TOMOE_CSS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CSS_PAINT_STOPS   6
#define CSS_PAINT_SHADOWS 4

enum css_builtin {
    CSS_BUILTIN_UA = 0,
    CSS_BUILTIN_KIT = 1,
    CSS_BUILTIN_THEME_DARK = 2,
    CSS_BUILTIN_THEME_LIGHT = 3
};

const char *css_builtin_sheet(enum css_builtin which, size_t *len_out);

enum css_origin {
    CSS_ORIGIN_UA = 0,
    CSS_ORIGIN_KIT = 1,
    CSS_ORIGIN_THEME = 2,
    CSS_ORIGIN_AUTHOR = 3
};

enum css_state_bit {
    CSS_STATE_HOVER        = 1u << 0,
    CSS_STATE_ACTIVE       = 1u << 1,
    CSS_STATE_FOCUS        = 1u << 2,
    CSS_STATE_FOCUS_WITHIN = 1u << 3
};

struct css_media {
    double width;
    double height;
    double scale;
    bool dark;
    bool reduced_motion;
};

typedef void (*css_measure_text_fn)(void *ctx, const char *text, const char *font,
    double size, double line_height, double *width_out, double *height_out);

struct css_font_metrics {
    double ascent, descent, cap_height, x_height;
    double text_ascent, text_descent;
};

typedef void (*css_font_metrics_fn)(void *ctx, const char *text, const char *font,
    double size, double line_height, struct css_font_metrics *out);

enum css_paint_fill {
    CSS_FILL_SOLID = 0,
    CSS_FILL_LINEAR = 1,
    CSS_FILL_RADIAL = 2
};

struct css_paint_shape {
    double x, y, width, height, radius, stroke;
    uint32_t rgba;
    int fill;
    double geometry[4];
    int stop_count;
    double stop_at[CSS_PAINT_STOPS];
    uint32_t stop_rgba[CSS_PAINT_STOPS];
    int shadow_count;
    double shadow[CSS_PAINT_SHADOWS][4];
    uint32_t shadow_rgba[CSS_PAINT_SHADOWS];
    uint8_t shadow_inset[CSS_PAINT_SHADOWS];
    const double *points;
    long point_count;
};

struct css_painter {
    void (*shape)(void *ctx, const struct css_paint_shape *shape);
    void (*text)(void *ctx, double x, double y, const char *text,
        const char *font, double size, double line_height,
        uint32_t rgba, int rotate);
    void (*hit)(void *ctx, const char *key, const char *on_click,
        const char *on_hover, int x, int y, int width, int height);
    void (*clip_push)(void *ctx, int x, int y, int width, int height);
    void (*clip_pop)(void *ctx);
    void (*custom)(void *ctx, void *userdata, double x, double y,
        double width, double height, double alpha);
};

struct css_input_attr {
    const char *name;
    const char *value;
};

struct css_input_node {
    const char *tag;
    const char *key;
    const char *id;
    const char *class_list;
    const char *style;
    const char *text;
    const char *on_click;
    const char *on_hover;
    const struct css_input_attr *attrs;
    size_t attr_count;
    const struct css_input_node *children;
    size_t child_count;
    void *userdata;
};

struct css_sheet_desc {
    const char *owner;
    const char *name;
    const char *layer;
    enum css_origin origin;
    const char *css;
    size_t len;
};

struct css_hit_result {
    bool hit;
    uint32_t node_id;
    const char *key;
    const char *on_click;
    const char *on_hover;
    const char *cursor;
    double local_x;
    double local_y;
};

struct css_box {
    double x, y, width, height;
    double content_x, content_y, content_width, content_height;
};

struct css_stats {
    uint32_t rules_kept;
    uint32_t rules_dropped;
    uint32_t decls_kept;
    uint32_t decls_dropped;
    uint32_t unsupported_props;
    uint32_t keyframes_kept;
    uint32_t nodes_active;
    uint32_t restyled_last;
    uint32_t relaid_last;
};

struct css_doc;
struct css_sheet;

struct css_sheet *css_sheet_parse(const char *css, size_t len, enum css_origin origin,
    const char *default_layer, struct css_stats *stats_out);
void css_sheet_destroy(struct css_sheet *sheet);

struct css_doc *css_doc_create(css_measure_text_fn measure_text, void *measure_ctx);
void css_doc_set_font_metrics(struct css_doc *doc, css_font_metrics_fn font_metrics);
void css_doc_destroy(struct css_doc *doc);

void css_doc_set_media(struct css_doc *doc, const struct css_media *media);
bool css_doc_set_sheets(struct css_doc *doc, const struct css_sheet_desc *sheets, size_t count);

bool css_doc_reconcile(struct css_doc *doc, const struct css_input_node *root, double now);

void css_doc_layout(struct css_doc *doc, double avail_width, double avail_height);
void css_doc_layout_ex(struct css_doc *doc, double avail_width, double avail_height,
    bool definite_width, bool definite_height);

bool css_doc_pointer(struct css_doc *doc, double x, double y, uint32_t buttons,
    double now, struct css_hit_result *hit_out);
void css_doc_pointer_leave(struct css_doc *doc, double now, bool *repaint_out);

bool css_doc_tick(struct css_doc *doc, double now, double *next_deadline_out);

void css_doc_paint(struct css_doc *doc, const struct css_painter *painter, void *painter_ctx);

double css_doc_backdrop_blur(const struct css_doc *doc);
double css_doc_backdrop_radius(const struct css_doc *doc);

bool css_doc_node_box(const struct css_doc *doc, const char *key_or_id, struct css_box *out);
bool css_doc_root_box(const struct css_doc *doc, struct css_box *out);
bool css_doc_root_outer_box(const struct css_doc *doc, struct css_box *out);
bool css_doc_ink_box(const struct css_doc *doc, struct css_box *out);
bool css_doc_node_style(const struct css_doc *doc, const char *key_or_id,
    uint32_t *color_out, uint32_t *bg_out, double *opacity_out, double *font_size_out);
bool css_doc_node_state(const struct css_doc *doc, const char *key_or_id, uint32_t *state_out);
void css_doc_stats(const struct css_doc *doc, struct css_stats *out);

#endif
