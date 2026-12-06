#ifndef TOMOE_UI_H
#define TOMOE_UI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <wayland-server-protocol.h>

#define UI_SHAPE_STOPS 6
#define UI_SHAPE_SHADOWS 4
#define UI_SHAPE_POINTS 1024

enum ui_fill { UI_FILL_SOLID, UI_FILL_LINEAR, UI_FILL_RADIAL };

struct box;
struct output;
struct presentation;
struct tomoe;
struct ui_set;
struct ui_surface;
struct frame;
struct css_doc;
struct css_sheet_desc;
struct ui_dom;

enum { UI_LAYER_SCREENSHOT = 4 };

struct ui_hit {
    const char *owner;
    const char *name;
    const char *output;
    const char *key;
    const char *command, *hover;
    uint64_t source_id;
    uint64_t callback_id;
    double x;
    double y;
};

int tomoe_present_ui_surface(struct tomoe *s, const char *owner,
    uint64_t source_id, const char *name, const char *output,
    uint64_t plan_id, int x, int y, int width, int height, int layer,
    int click_through, int slide, int blur, uint32_t attach, int attach_axes, int drawn);
int tomoe_present_ui_clip(struct tomoe *s, int x, int y, int width, int height);
int tomoe_present_ui_asset_ref(struct tomoe *s, uint64_t id);
int tomoe_present_ui_backdrop(struct tomoe *s, uint64_t id, double fps, double idle);
int tomoe_present_ui_shader_inputs(struct tomoe *s, const double *data, int data_count,
    const uint32_t *windows, int window_count, int clocked, double clock, double until,
    double reach, int opaque);
int tomoe_present_ui_trail(struct tomoe *s, double cell, double life, int steps,
    uint32_t rgba, double fps, double idle);
int tomoe_present_ui_asset(struct tomoe *s, uint64_t id,
    double x, double y, double width, double height, int tint, uint32_t rgba);
struct ui_shape {
    double x, y, width, height, radius, stroke;
    uint32_t rgba;
    int fill;
    double geometry[4];
    int stop_count;
    double stop_at[UI_SHAPE_STOPS];
    uint32_t stop_rgba[UI_SHAPE_STOPS];
    int shadow_count;
    double shadow[UI_SHAPE_SHADOWS][4];
    uint32_t shadow_rgba[UI_SHAPE_SHADOWS];
    uint8_t shadow_inset[UI_SHAPE_SHADOWS];
    const double *points;
    long point_count;
};

struct ui_dom_embed_op {
    int kind;
    struct ui_shape shape;
    double *points;
    double start, end;
    int rotate, tint, markup;
    uint64_t asset;
    char *text, *font;
    int clip[4];
};

struct ui_dom_embed_hit {
    char *key, *command, *hover;
    int x, y, width, height;
};

struct ui_dom_embed {
    uint64_t image_asset;
    struct ui_dom_embed_op *ops;
    size_t op_count;
    struct ui_dom_embed_hit *hits;
    size_t hit_count;
};

struct ui_dom {
    size_t references;
    char *owner, *name, *output;
    struct css_doc *doc;
    double scale;
    uint64_t sheet_hash;
    uint32_t bg_rgba;
    bool has_bg;
    bool has_blur_box;
    double blur_x, blur_y, blur_w, blur_h;
    int pad_left, pad_top, pad_right, pad_bottom;
    double next_deadline;
    bool pointer_inside;
    struct ui_dom_embed *embeds;
    size_t embed_count;
};

struct ui_dom *ui_dom_acquire(struct tomoe *s, const char *owner, const char *name,
    const char *output, double scale);
void ui_dom_ref(struct ui_dom *dom);
void ui_dom_unref(struct ui_dom *dom);
void ui_dom_replace_embeds(struct ui_dom *dom, struct ui_dom_embed *embeds, size_t count);
int tomoe_present_ui_dom(struct tomoe *s, struct ui_dom *dom);
void ui_dom_reload_sheets(struct tomoe *s, const struct css_sheet_desc *sheets,
    size_t count, uint64_t sheet_hash, bool dark, bool reduced_motion);

int tomoe_present_ui_shape(struct tomoe *s, const struct ui_shape *shape);
int tomoe_present_ui_text(struct tomoe *s, double x, double y,
    const char *text, const char *font, double size, double line_height,
    uint32_t rgba, int rotate, int markup);
int tomoe_present_ui_arc(struct tomoe *s, double cx, double cy, double radius,
    double thickness, double start, double end, uint32_t rgba);
int tomoe_present_ui_hit(struct tomoe *s, const char *key, const char *command,
    const char *hover, int x, int y, int width, int height);
int tomoe_present_ui_end(struct tomoe *s);
int tomoe_present_ui_cancel(struct tomoe *s, const char *owner, const char *name,
    const char *output);

uint64_t tomoe_ui_text_size(const char *text, const char *font,
    double size, double line_height, int markup);
struct css_font_metrics;
void tomoe_ui_font_metrics(const char *text, const char *font, double size,
    double line_height, double scale, struct css_font_metrics *out);
const char *tomoe_ui_stats(struct tomoe *s);

bool ui_hit_at(struct tomoe *s, double x, double y, struct ui_hit *out);
bool ui_damage_since(const struct ui_surface *surface, uint64_t seq, struct box *out);
void ui_render(struct output *o, struct frame *f, const struct presentation *plan, int layer);
void ui_output_finish(struct tomoe *s, const char *output);
bool ui_on_output(struct output *o, int layer);
size_t ui_claim(struct output *o, int layer, struct box *boxes, bool *blurs, size_t max);
bool ui_prepare(struct tomoe *s);
void ui_publish(struct tomoe *s);
bool ui_animate_step(struct tomoe *s, double now);
bool ui_animate_active(struct output *o, double now, bool moved, bool track, bool recorded);
void ui_hold_resume(struct tomoe *s);
void ui_backdrops_ready(struct tomoe *s);
void ui_pointer_moved(struct tomoe *s);
void ui_pointer_buttons(struct tomoe *s, uint32_t buttons);
void ui_layout_finish(void);
void ui_set_finish(struct ui_set *set);
void ui_trim(struct tomoe *s);
void ui_finish(struct tomoe *s);

void ui_input_finish(struct tomoe *s);

#endif
