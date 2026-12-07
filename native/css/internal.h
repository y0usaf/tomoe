#ifndef TOMOE_CSS_INTERNAL_H
#define TOMOE_CSS_INTERNAL_H

#include "css.h"

#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CSS_MAX_NODES           2048
#define CSS_FIRST_NODES         16
#define CSS_MAX_SHEET_BYTES     (2u * 1024u * 1024u)
#define CSS_MAX_ARENA_BYTES     (16u * 1024u * 1024u)
#define CSS_MAX_RULES           8192
#define CSS_MAX_KEYFRAMES       256
#define CSS_MAX_KF_STOPS        16
#define CSS_MAX_LAYERS          64
#define CSS_MAX_SHEETS          64
#define CSS_MAX_VAR_DEPTH       16
#define CSS_MAX_CALC_DEPTH      32
#define CSS_MAX_NEST_DEPTH      12
#define CSS_MAX_SEL_PARTS       16
#define CSS_MAX_SEL_LIST        32
#define CSS_MAX_CLASSES         16
#define CSS_MAX_ATTRS           16
#define CSS_MAX_CPROP_ENTRIES   2048
#define CSS_MAX_EXPAND_SLOTS    512
#define CSS_EXPAND_SLOT_LEN     256
#define CSS_MAX_TRANSITIONS     8
#define CSS_MAX_ANIMATIONS      4
#define CSS_MAX_GRID_DEFS       64
#define CSS_MAX_GRID_TRACKS     32
#define CSS_MAX_MATCHED_RULES   512
#define CSS_MAX_INLINE_DECLS    64
#define CSS_MAX_VAR_BUF         4096
#define CSS_MAX_FONT_LEN        128
#define CSS_MAX_TEXT_SCRATCH    1024
#define CSS_MAX_CLIP_DEPTH      32
#define CSS_MAX_MEDIA_CONDS     8
#define CSS_MAX_FLEX_SCRATCH    512

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

struct css_arena_block {
    struct css_arena_block *next;
    size_t used;
    size_t size;
    unsigned char data[];
};

struct css_arena {
    struct css_arena_block *head;
    size_t total_bytes;
    size_t max_bytes;
};

void css_arena_init(struct css_arena *a, size_t max_bytes);
void *css_arena_alloc(struct css_arena *a, size_t size);
char *css_arena_strndup(struct css_arena *a, const char *s, size_t len);
char *css_arena_strdup(struct css_arena *a, const char *s);
void css_arena_reset(struct css_arena *a);
void css_arena_destroy(struct css_arena *a);

static inline double css_clamp01(double v) { return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v); }

static inline char css_ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static inline bool css_strcaseeq_n(const char *a, size_t alen, const char *b) {
    size_t blen = strlen(b);
    if (alen != blen) return false;
    for (size_t i = 0; i < alen; i++)
        if (css_ascii_lower(a[i]) != css_ascii_lower(b[i])) return false;
    return true;
}

static inline bool css_strcaseeq(const char *a, const char *b) {
    if (!a || !b) return a == b;
    while (*a && *b) {
        if (css_ascii_lower(*a) != css_ascii_lower(*b)) return false;
        a++; b++;
    }
    return *a == *b;
}

static inline uint32_t css_fnv1a(const char *s, size_t len) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++) {
        h ^= (unsigned char)s[i];
        h *= 16777619u;
    }
    return h;
}

static inline uint32_t css_fnv1a_lower(const char *s, size_t len) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++) {
        h ^= (unsigned char)css_ascii_lower(s[i]);
        h *= 16777619u;
    }
    return h;
}

enum css_prop_id {
    CSS_PROP_UNKNOWN = 0,
    CSS_PROP_CUSTOM,

    CSS_PROP_DISPLAY,
    CSS_PROP_FLEX_DIRECTION,
    CSS_PROP_FLEX_WRAP,
    CSS_PROP_FLEX,
    CSS_PROP_FLEX_GROW,
    CSS_PROP_FLEX_SHRINK,
    CSS_PROP_FLEX_BASIS,
    CSS_PROP_ORDER,
    CSS_PROP_GAP,
    CSS_PROP_ROW_GAP,
    CSS_PROP_COLUMN_GAP,
    CSS_PROP_JUSTIFY_CONTENT,
    CSS_PROP_ALIGN_ITEMS,
    CSS_PROP_ALIGN_SELF,
    CSS_PROP_ALIGN_CONTENT,
    CSS_PROP_PLACE_ITEMS,
    CSS_PROP_GRID_TEMPLATE_COLUMNS,
    CSS_PROP_GRID_TEMPLATE_ROWS,
    CSS_PROP_GRID_COLUMN,
    CSS_PROP_GRID_ROW,

    CSS_PROP_WIDTH,
    CSS_PROP_HEIGHT,
    CSS_PROP_MIN_WIDTH,
    CSS_PROP_MAX_WIDTH,
    CSS_PROP_MIN_HEIGHT,
    CSS_PROP_MAX_HEIGHT,
    CSS_PROP_ASPECT_RATIO,
    CSS_PROP_BOX_SIZING,
    CSS_PROP_MARGIN,
    CSS_PROP_MARGIN_TOP,
    CSS_PROP_MARGIN_RIGHT,
    CSS_PROP_MARGIN_BOTTOM,
    CSS_PROP_MARGIN_LEFT,
    CSS_PROP_PADDING,
    CSS_PROP_PADDING_TOP,
    CSS_PROP_PADDING_RIGHT,
    CSS_PROP_PADDING_BOTTOM,
    CSS_PROP_PADDING_LEFT,

    CSS_PROP_POSITION,
    CSS_PROP_INSET,
    CSS_PROP_TOP,
    CSS_PROP_RIGHT,
    CSS_PROP_BOTTOM,
    CSS_PROP_LEFT,
    CSS_PROP_Z_INDEX,
    CSS_PROP_OVERFLOW,
    CSS_PROP_OVERFLOW_X,
    CSS_PROP_OVERFLOW_Y,

    CSS_PROP_BORDER,
    CSS_PROP_BORDER_TOP,
    CSS_PROP_BORDER_RIGHT,
    CSS_PROP_BORDER_BOTTOM,
    CSS_PROP_BORDER_LEFT,
    CSS_PROP_BORDER_WIDTH,
    CSS_PROP_BORDER_TOP_WIDTH,
    CSS_PROP_BORDER_RIGHT_WIDTH,
    CSS_PROP_BORDER_BOTTOM_WIDTH,
    CSS_PROP_BORDER_LEFT_WIDTH,
    CSS_PROP_BORDER_COLOR,
    CSS_PROP_BORDER_TOP_COLOR,
    CSS_PROP_BORDER_RIGHT_COLOR,
    CSS_PROP_BORDER_BOTTOM_COLOR,
    CSS_PROP_BORDER_LEFT_COLOR,
    CSS_PROP_BORDER_STYLE,
    CSS_PROP_BORDER_TOP_STYLE,
    CSS_PROP_BORDER_RIGHT_STYLE,
    CSS_PROP_BORDER_BOTTOM_STYLE,
    CSS_PROP_BORDER_LEFT_STYLE,
    CSS_PROP_BORDER_RADIUS,
    CSS_PROP_BACKGROUND,
    CSS_PROP_BACKGROUND_COLOR,
    CSS_PROP_BACKGROUND_IMAGE,
    CSS_PROP_BOX_SHADOW,
    CSS_PROP_OUTLINE,
    CSS_PROP_OUTLINE_WIDTH,
    CSS_PROP_OUTLINE_COLOR,
    CSS_PROP_OUTLINE_STYLE,
    CSS_PROP_OUTLINE_OFFSET,
    CSS_PROP_OPACITY,
    CSS_PROP_VISIBILITY,
    CSS_PROP_POINTER_EVENTS,
    CSS_PROP_CURSOR,
    CSS_PROP_BACKDROP_FILTER,

    CSS_PROP_COLOR,
    CSS_PROP_FONT,
    CSS_PROP_FONT_FAMILY,
    CSS_PROP_FONT_SIZE,
    CSS_PROP_FONT_WEIGHT,
    CSS_PROP_FONT_STYLE,
    CSS_PROP_LINE_HEIGHT,
    CSS_PROP_LETTER_SPACING,
    CSS_PROP_TEXT_ALIGN,
    CSS_PROP_WHITE_SPACE,
    CSS_PROP_TEXT_OVERFLOW,
    CSS_PROP_TEXT_TRANSFORM,
    CSS_PROP_TEXT_BOX,
    CSS_PROP_TEXT_BOX_TRIM,
    CSS_PROP_TEXT_BOX_EDGE,

    CSS_PROP_TRANSFORM,
    CSS_PROP_TRANSFORM_ORIGIN,

    CSS_PROP_TRANSITION,
    CSS_PROP_TRANSITION_PROPERTY,
    CSS_PROP_TRANSITION_DURATION,
    CSS_PROP_TRANSITION_TIMING_FUNCTION,
    CSS_PROP_TRANSITION_DELAY,

    CSS_PROP_ANIMATION,
    CSS_PROP_ANIMATION_NAME,
    CSS_PROP_ANIMATION_DURATION,
    CSS_PROP_ANIMATION_TIMING_FUNCTION,
    CSS_PROP_ANIMATION_DELAY,
    CSS_PROP_ANIMATION_ITERATION_COUNT,
    CSS_PROP_ANIMATION_DIRECTION,
    CSS_PROP_ANIMATION_FILL_MODE,
    CSS_PROP_ANIMATION_PLAY_STATE,
    CSS_PROP_COUNT
};

enum css_prop_id css_lookup_prop(const char *name, size_t len);

enum css_combinator {
    CSS_COMB_NONE = 0,
    CSS_COMB_DESCENDANT,
    CSS_COMB_CHILD,
    CSS_COMB_NEXT_SIB,
    CSS_COMB_SUB_SIB
};

enum css_attr_op {
    CSS_ATTR_EXISTS = 0,
    CSS_ATTR_EQ,
    CSS_ATTR_WORD,
    CSS_ATTR_PREFIX,
    CSS_ATTR_SUFFIX,
    CSS_ATTR_SUBSTR
};

enum css_pseudo_mask {
    CSS_P_ROOT         = 1u << 0,
    CSS_P_HOVER        = 1u << 1,
    CSS_P_ACTIVE       = 1u << 2,
    CSS_P_FOCUS        = 1u << 3,
    CSS_P_FOCUS_WITHIN = 1u << 4,
    CSS_P_FIRST_CHILD  = 1u << 5,
    CSS_P_LAST_CHILD   = 1u << 6,
    CSS_P_ONLY_CHILD   = 1u << 7,
    CSS_P_EMPTY        = 1u << 8,
    CSS_P_NTH_CHILD    = 1u << 9,
    CSS_P_NEVER_MATCH  = 1u << 10
};

struct css_sel_attr {
    const char *name;
    const char *val;
    uint8_t op;
    bool icase;
};

struct css_sel_list;

enum css_func_pseudo_kind {
    CSS_FP_NOT = 0,
    CSS_FP_IS,
    CSS_FP_WHERE
};

struct css_func_pseudo {
    struct css_func_pseudo *next;
    uint8_t kind;
    struct css_sel_list *args;
};

struct css_compound {
    const char *tag;
    const char *id;
    const char *classes[8];
    uint8_t class_count;
    struct css_sel_attr *attrs;
    uint8_t attr_count;
    uint32_t pseudos;
    int16_t nth_a;
    int16_t nth_b;
    struct css_func_pseudo *func_pseudos;
};

struct css_spec {
    uint16_t a;
    uint16_t b;
    uint16_t c;
};

struct css_selector {
    struct css_compound *parts;
    uint8_t *combs;
    uint8_t count;
    struct css_spec spec;
};

struct css_sel_list {
    struct css_selector *items;
    uint8_t count;
};

enum css_media_feat {
    CSS_MF_ALWAYS_TRUE = 0,
    CSS_MF_ALWAYS_FALSE,
    CSS_MF_MIN_WIDTH,
    CSS_MF_MAX_WIDTH,
    CSS_MF_ORIENTATION_LANDSCAPE,
    CSS_MF_ORIENTATION_PORTRAIT,
    CSS_MF_PREFERS_DARK,
    CSS_MF_PREFERS_LIGHT,
    CSS_MF_REDUCED_MOTION,
    CSS_MF_NO_PREF_MOTION
};

struct css_media_cond {
    uint8_t feat;
    bool negated;
    float value;
};

struct css_media_query {
    struct css_media_cond conds[CSS_MAX_MEDIA_CONDS];
    uint8_t count;
    bool negated_all;
    struct css_media_query *or_next;
};

struct css_decl {
    uint16_t prop;
    bool important;
    const char *name;
    uint16_t name_len;
    const char *val;
    uint16_t val_len;
};

struct css_rule {
    struct css_selector sel;
    struct css_decl *decls;
    uint16_t decl_count;
    const char *layer;
    struct css_media_query *media;
    uint32_t order;
};

struct css_kf_stop {
    float offset;
    struct css_decl *decls;
    uint16_t decl_count;
};

struct css_keyframes {
    const char *name;
    struct css_kf_stop stops[CSS_MAX_KF_STOPS];
    uint8_t stop_count;
    const char *layer;
    uint32_t order;
};

struct css_sheet {
    struct css_arena arena;
    enum css_origin origin;
    const char *owner;
    const char *name;
    const char *default_layer;
    struct css_rule *rules;
    uint32_t rule_count;
    uint32_t rule_cap;
    struct css_keyframes *keyframes;
    uint16_t kf_count;
    uint16_t kf_cap;
    const char *declared_layers[CSS_MAX_LAYERS];
    uint8_t declared_layer_count;
    struct css_stats stats;
};

enum css_len_kind {
    CSS_LEN_AUTO = 0,
    CSS_LEN_PX,
    CSS_LEN_NONE,
    CSS_LEN_FR
};

struct css_len {
    float px;
    float pct;
    uint8_t kind;
};

enum css_display {
    CSS_DISP_BLOCK = 0,
    CSS_DISP_INLINE,
    CSS_DISP_FLEX,
    CSS_DISP_INLINE_FLEX,
    CSS_DISP_GRID,
    CSS_DISP_NONE
};

enum css_position {
    CSS_POS_STATIC = 0,
    CSS_POS_RELATIVE,
    CSS_POS_ABSOLUTE,
    CSS_POS_FIXED
};

enum css_box_sizing {
    CSS_BOX_CONTENT = 0,
    CSS_BOX_BORDER
};

enum css_flex_dir {
    CSS_FDIR_ROW = 0,
    CSS_FDIR_ROW_REV,
    CSS_FDIR_COL,
    CSS_FDIR_COL_REV
};

enum css_flex_wrap {
    CSS_FWRAP_NOWRAP = 0,
    CSS_FWRAP_WRAP,
    CSS_FWRAP_WRAP_REV
};

enum css_align {
    CSS_ALIGN_AUTO = 0,
    CSS_ALIGN_STRETCH,
    CSS_ALIGN_START,
    CSS_ALIGN_END,
    CSS_ALIGN_CENTER,
    CSS_ALIGN_BASELINE,
    CSS_ALIGN_SPACE_BETWEEN,
    CSS_ALIGN_SPACE_AROUND,
    CSS_ALIGN_SPACE_EVENLY
};

enum css_overflow {
    CSS_OVF_VISIBLE = 0,
    CSS_OVF_HIDDEN,
    CSS_OVF_CLIP
};

enum css_border_style {
    CSS_BSTYLE_NONE = 0,
    CSS_BSTYLE_SOLID
};

enum css_text_align {
    CSS_TALIGN_LEFT = 0,
    CSS_TALIGN_CENTER,
    CSS_TALIGN_RIGHT
};

enum css_white_space {
    CSS_WS_NORMAL = 0,
    CSS_WS_NOWRAP,
    CSS_WS_PRE
};

enum css_text_transform {
    CSS_TTRANS_NONE = 0,
    CSS_TTRANS_UPPER,
    CSS_TTRANS_LOWER,
    CSS_TTRANS_CAP
};

enum css_text_box_trim {
    CSS_TBOX_TRIM_START = 1u << 0,
    CSS_TBOX_TRIM_END = 1u << 1
};

enum css_text_box_edge {
    CSS_TBOX_EDGE_TEXT = 0,
    CSS_TBOX_EDGE_CAP,
    CSS_TBOX_EDGE_EX,
    CSS_TBOX_EDGE_ALPHABETIC
};

enum css_timing_kind {
    CSS_TIMING_EASE = 0,
    CSS_TIMING_LINEAR,
    CSS_TIMING_EASE_IN,
    CSS_TIMING_EASE_OUT,
    CSS_TIMING_EASE_IN_OUT,
    CSS_TIMING_CUBIC_BEZIER,
    CSS_TIMING_STEPS
};

struct css_timing {
    uint8_t kind;
    float x1, y1, x2, y2;
    int steps;
    bool step_start;
};

enum css_anim_prop {
    CSS_AP_NONE = 0,
    CSS_AP_ALL,
    CSS_AP_OPACITY,
    CSS_AP_COLOR,
    CSS_AP_BG_COLOR,
    CSS_AP_BORDER_COLOR,
    CSS_AP_OUTLINE_COLOR,
    CSS_AP_WIDTH,
    CSS_AP_HEIGHT,
    CSS_AP_TOP,
    CSS_AP_RIGHT,
    CSS_AP_BOTTOM,
    CSS_AP_LEFT,
    CSS_AP_PADDING_TOP,
    CSS_AP_PADDING_RIGHT,
    CSS_AP_PADDING_BOTTOM,
    CSS_AP_PADDING_LEFT,
    CSS_AP_MARGIN_TOP,
    CSS_AP_MARGIN_RIGHT,
    CSS_AP_MARGIN_BOTTOM,
    CSS_AP_MARGIN_LEFT,
    CSS_AP_BORDER_WIDTH,
    CSS_AP_BORDER_RADIUS,
    CSS_AP_FONT_SIZE,
    CSS_AP_GAP,
    CSS_AP_TRANSFORM,
    CSS_AP_BOX_SHADOW,
    CSS_AP_COUNT
};

struct css_trans_spec {
    uint8_t prop;
    float duration;
    float delay;
    struct css_timing timing;
};

enum css_anim_dir {
    CSS_ADIR_NORMAL = 0,
    CSS_ADIR_REVERSE,
    CSS_ADIR_ALT,
    CSS_ADIR_ALT_REV
};

enum css_anim_fill {
    CSS_AFILL_NONE = 0,
    CSS_AFILL_FORWARDS,
    CSS_AFILL_BACKWARDS,
    CSS_AFILL_BOTH
};

struct css_anim_spec {
    char name[64];
    float duration;
    float delay;
    float iterations;
    uint8_t direction;
    uint8_t fill_mode;
    bool paused;
    struct css_timing timing;
};

struct css_shadow {
    float x, y, blur, spread;
    uint32_t rgba;
    uint8_t inset;
};

struct css_transform {
    bool active;
    struct css_len tx;
    struct css_len ty;
    float sx;
    float sy;
    float rotate_deg;
    struct css_len origin_x;
    struct css_len origin_y;
};

struct css_grid_def {
    bool in_use;
    struct css_len cols[CSS_MAX_GRID_TRACKS];
    uint8_t col_count;
    struct css_len rows[CSS_MAX_GRID_TRACKS];
    uint8_t row_count;
};

struct css_style {
    uint8_t display;
    uint8_t position;
    uint8_t box_sizing;
    uint8_t flex_dir;
    uint8_t flex_wrap;
    uint8_t justify_content;
    uint8_t align_items;
    uint8_t align_self;
    uint8_t align_content;
    uint8_t overflow_x;
    uint8_t overflow_y;
    uint8_t border_style[4];
    uint8_t outline_style;
    uint8_t visibility;
    uint8_t pointer_events;
    uint8_t text_align;
    uint8_t white_space;
    uint8_t text_overflow;
    uint8_t text_transform;
    uint8_t text_box_trim;
    uint8_t text_box_over;
    uint8_t text_box_under;
    uint8_t font_style;
    bool z_index_auto;
    int32_t z_index;
    int32_t order;
    int16_t font_weight;
    int16_t grid_slot;
    int16_t grid_col_start;
    int16_t grid_col_span;
    int16_t grid_row_start;
    int16_t grid_row_span;

    struct css_len width, height;
    struct css_len min_width, max_width;
    struct css_len min_height, max_height;
    float aspect_ratio;

    struct css_len flex_basis;
    float flex_grow;
    float flex_shrink;

    struct css_len margin[4];
    struct css_len padding[4];
    struct css_len inset[4];
    struct css_len row_gap, col_gap;

    float border_width[4];
    uint32_t border_color[4];
    float border_radius;

    uint32_t bg_color;
    uint8_t bg_fill;
    float bg_geom[4];
    uint8_t bg_stop_count;
    float bg_stop_at[CSS_PAINT_STOPS];
    uint32_t bg_stop_rgba[CSS_PAINT_STOPS];

    uint8_t shadow_count;
    struct css_shadow shadows[CSS_PAINT_SHADOWS];

    float outline_width;
    float outline_offset;
    uint32_t outline_color;

    float opacity;
    float backdrop_blur;

    uint32_t color;
    uint8_t currentcolor_mask;

    char font_family[CSS_MAX_FONT_LEN];
    float font_size;
    float line_height;
    bool line_height_is_mult;
    float line_height_mult;
    float letter_spacing;

    const char *cursor;

    struct css_transform transform;

    uint8_t trans_count;
    struct css_trans_spec trans[CSS_MAX_TRANSITIONS];

    uint8_t anim_count;
    struct css_anim_spec anims[CSS_MAX_ANIMATIONS];
};

struct css_active_trans {
    uint8_t prop;
    double start_time;
    float duration;
    float delay;
    struct css_timing timing;

    union {
        float f;
        uint32_t c;
        struct css_len len;
        struct css_transform tr;
        struct { uint8_t count; struct css_shadow s[CSS_PAINT_SHADOWS]; } sh;
    } from, to;
};

struct css_active_anim {
    struct css_anim_spec spec;
    double start_time;
    bool active;
};

struct css_cprop_entry {
    const char *name;
    uint16_t name_len;
    const char *val;
    uint16_t val_len;
    int16_t expand_slot;
    int32_t next;
};

enum css_dirty_flags {
    CSS_DIRTY_STYLE       = 1u << 0,
    CSS_DIRTY_LAYOUT      = 1u << 1,
    CSS_DIRTY_PAINT       = 1u << 2,
    CSS_DIRTY_SUBTREE_STYLE  = 1u << 3,
    CSS_DIRTY_SUBTREE_LAYOUT = 1u << 4
};

struct css_attr_val {
    const char *name;
    const char *val;
};

struct css_node {
    bool in_use;
    uint32_t id_num;
    int32_t parent;
    int32_t first_child;
    int32_t last_child;
    int32_t prev_sib;
    int32_t next_sib;
    int32_t child_count;
    int32_t sibling_index;

    const char *tag;
    const char *key;
    const char *id;
    const char *class_raw;
    const char *classes[CSS_MAX_CLASSES];
    uint8_t class_count;
    struct css_attr_val attrs[CSS_MAX_ATTRS];
    uint8_t attr_count;
    const char *inline_style;
    const char *text;
    const char *on_click;
    const char *on_hover;
    void *userdata;

    uint32_t state;
    uint32_t dirty;
    bool has_styled;

    int32_t cprop_head;

    struct css_style computed;
    struct css_style effective;

    struct css_active_trans active_trans[CSS_MAX_TRANSITIONS];
    uint8_t active_trans_count;
    struct css_active_anim active_anims[CSS_MAX_ANIMATIONS];
    uint8_t active_anim_count;

    double x, y, w, h;
    double cx, cy, cw, ch;
    double last_avail_w, last_avail_h;
    bool layout_valid;

    double mat[6];
    bool has_mat;
};

struct css_matched_rule {
    const struct css_sheet *sheet;
    const struct css_rule *rule;
    uint16_t layer_rank;
    uint32_t global_order;
};

struct css_flex_item {
    int32_t node_idx;
    int32_t dom_order;
    int32_t css_order;
    double base_main;
    double hyp_main;
    double final_main;
    double min_main;
    double max_main;
    double cross_size;
    double min_cross;
    double max_cross;
    double margin_main_start;
    double margin_main_end;
    double margin_cross_start;
    double margin_cross_end;
    bool auto_main_start;
    bool auto_main_end;
    bool auto_cross_start;
    bool auto_cross_end;
    bool frozen;
    int line;
};

struct css_sc_entry {
    int32_t node_idx;
    int32_t z_index;
    int32_t tree_order;
};

struct css_doc {
    css_measure_text_fn measure_text;
    css_font_metrics_fn font_metrics;
    void *measure_ctx;

    struct css_media media;
    double last_now;

    struct css_sheet *sheets[CSS_MAX_SHEETS];
    size_t sheet_count;

    const char *layer_names[4][CSS_MAX_LAYERS];
    uint8_t layer_counts[4];

    struct css_arena tree_arenas[2];
    int active_arena;

    struct css_node *nodes;
    int32_t node_capacity;
    int32_t root;
    uint32_t next_node_id;
    uint32_t active_node_count;

    struct css_cprop_entry *cprops;
    int32_t cprop_free;
    char (*expand_bufs)[CSS_EXPAND_SLOT_LEN];
    int16_t expand_free[CSS_MAX_EXPAND_SLOTS];
    int16_t expand_free_count;

    struct css_grid_def grids[CSS_MAX_GRID_DEFS];

    int32_t hovered_node;
    int32_t active_node;
    int32_t focused_node;
    bool pointer_inside;
    double pointer_x, pointer_y;
    uint32_t pointer_buttons;
    double avail_w, avail_h;
    bool has_layout_size;

    struct css_matched_rule matched[CSS_MAX_MATCHED_RULES];
    struct css_decl inline_decls[CSS_MAX_INLINE_DECLS];
    struct css_arena inline_scratch;
    char var_buf_a[CSS_MAX_VAR_BUF];
    char var_buf_b[CSS_MAX_VAR_BUF];
    char text_scratch[CSS_MAX_TEXT_SCRATCH];
    bool definite_w, definite_h;
    struct css_flex_item flex_scratch[CSS_MAX_FLEX_SCRATCH];
    struct css_sc_entry sc_scratch[CSS_MAX_NODES];
    uint8_t grid_occ[256 * 32];

    struct css_stats stats;
};

size_t css_parse_inline_decls(const char *css, size_t len,
    struct css_decl *out, size_t cap, struct css_arena *scratch);
bool css_eval_media(const struct css_media_query *mq, const struct css_media *media);

struct css_val_ctx {
    struct css_doc *doc;
    int32_t node_idx;
    float font_size;
    float parent_font_size;
    float root_font_size;
    uint32_t current_color;
};

bool css_expand_vars(struct css_doc *doc, int32_t node_idx,
    const char *in, size_t in_len, char *out, size_t out_cap, size_t *out_len,
    const char **visited, int depth);
bool css_parse_color(const char *s, size_t len, const struct css_val_ctx *ctx,
    uint32_t *rgba_out, bool *is_currentcolor);
bool css_parse_len(const char *s, size_t len, const struct css_val_ctx *ctx,
    bool allow_auto, bool allow_none, struct css_len *out);
void css_style_init_defaults(struct css_style *st, const struct css_style *parent);
bool css_apply_decl(struct css_doc *doc, int32_t node_idx, struct css_style *st,
    const struct css_decl *d, const struct css_val_ctx *ctx);
uint32_t css_lerp_color_premul(uint32_t c0, uint32_t c1, double t);
double css_eval_timing(const struct css_timing *tm, double t);
double css_resolve_len(struct css_len l, double ref);

void css_doc_rebuild_layers(struct css_doc *doc);
void css_node_free_cprops(struct css_doc *doc, int32_t idx);
void css_node_free_grid(struct css_doc *doc, struct css_style *st);
bool css_doc_restyle(struct css_doc *doc, double now);
bool css_doc_advance_anims(struct css_doc *doc, double now, double *next_deadline_out);
const char *css_lookup_cprop(const struct css_doc *doc, int32_t node_idx,
    const char *name, size_t name_len, size_t *val_len_out);

void css_layout_tree(struct css_doc *doc, double avail_w, double avail_h,
    bool definite_w, bool definite_h);
void css_transform_text(const char *in, uint8_t text_transform, char *out, size_t cap);
void css_format_font(const struct css_style *st, char *out, size_t cap);
struct css_text_line { size_t start, len; double width; };
void css_text_metrics(struct css_doc *doc, const struct css_style *st,
    const char *font_desc, const char *text, struct css_font_metrics *out);
void css_text_trim(const struct css_style *st, const struct css_font_metrics *m,
    double line_h, double *top_out, double *bottom_out);
size_t css_wrap_text(struct css_doc *doc, const struct css_style *st,
    const char *font_desc, const char *txt, double max_w,
    struct css_text_line *lines, size_t max_lines,
    double *max_line_w_out, double *line_h_out, double *total_h_out);
void css_mark_dirty(struct css_doc *doc, int32_t idx, uint32_t flags);

#endif
