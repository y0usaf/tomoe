#include "internal.h"

#ifdef CSS_HAS_BUILTIN_SHEETS
#include "ui_sheets.h"
#endif

const char *css_builtin_sheet(enum css_builtin which, size_t *len_out) {
    const char *ptr = "";
    size_t len = 0;
#ifdef CSS_HAS_BUILTIN_SHEETS
    switch (which) {
    case CSS_BUILTIN_UA:
        ptr = (const char *)css_builtin_ua_data;
        len = css_builtin_ua_len;
        break;
    case CSS_BUILTIN_KIT:
        ptr = (const char *)css_builtin_kit_data;
        len = css_builtin_kit_len;
        break;
    case CSS_BUILTIN_THEME_DARK:
        ptr = (const char *)css_builtin_theme_dark_data;
        len = css_builtin_theme_dark_len;
        break;
    case CSS_BUILTIN_THEME_LIGHT:
        ptr = (const char *)css_builtin_theme_light_data;
        len = css_builtin_theme_light_len;
        break;
    }
#else
    (void)which;
#endif
    if (len_out) *len_out = len;
    return ptr;
}

void css_arena_init(struct css_arena *a, size_t max_bytes) {
    memset(a, 0, sizeof(*a));
    a->max_bytes = max_bytes ? max_bytes : CSS_MAX_ARENA_BYTES;
}

void *css_arena_alloc(struct css_arena *a, size_t size) {
    if (!a || size == 0) return NULL;
    if (size > a->max_bytes) return NULL;
    size_t aligned = (size + 7u) & ~(size_t)7u;
    if (aligned < size) return NULL;
    if (!a->head || a->head->size - a->head->used < aligned) {
        size_t blk_sz = aligned > 16384u ? aligned : 16384u;
        if (blk_sz > a->max_bytes - a->total_bytes) {
            if (aligned > a->max_bytes - a->total_bytes) return NULL;
            blk_sz = aligned;
        }
        struct css_arena_block *b = malloc(sizeof(*b) + blk_sz);
        if (!b) return NULL;
        b->next = a->head;
        b->used = 0;
        b->size = blk_sz;
        a->head = b;
        a->total_bytes += blk_sz;
    }
    void *p = a->head->data + a->head->used;
    a->head->used += aligned;
    return p;
}

char *css_arena_strndup(struct css_arena *a, const char *s, size_t len) {
    if (!s) return NULL;
    char *copy = css_arena_alloc(a, len + 1);
    if (!copy) return NULL;
    if (len) memcpy(copy, s, len);
    copy[len] = '\0';
    return copy;
}

char *css_arena_strdup(struct css_arena *a, const char *s) {
    if (!s) return NULL;
    return css_arena_strndup(a, s, strlen(s));
}

void css_arena_reset(struct css_arena *a) {
    if (!a) return;

    if (!a->head) return;
    struct css_arena_block *keep = a->head;
    struct css_arena_block *cur = keep->next;
    while (cur) {
        struct css_arena_block *next = cur->next;
        free(cur);
        cur = next;
    }
    keep->next = NULL;
    keep->used = 0;
    a->total_bytes = keep->size;
}

void css_arena_destroy(struct css_arena *a) {
    if (!a) return;
    struct css_arena_block *cur = a->head;
    while (cur) {
        struct css_arena_block *next = cur->next;
        free(cur);
        cur = next;
    }
    a->head = NULL;
    a->total_bytes = 0;
}

struct prop_entry {
    const char *name;
    enum css_prop_id id;
};

static const struct prop_entry prop_table[] = {
    { "display", CSS_PROP_DISPLAY },
    { "flex-direction", CSS_PROP_FLEX_DIRECTION },
    { "flex-wrap", CSS_PROP_FLEX_WRAP },
    { "flex", CSS_PROP_FLEX },
    { "flex-grow", CSS_PROP_FLEX_GROW },
    { "flex-shrink", CSS_PROP_FLEX_SHRINK },
    { "flex-basis", CSS_PROP_FLEX_BASIS },
    { "order", CSS_PROP_ORDER },
    { "gap", CSS_PROP_GAP },
    { "row-gap", CSS_PROP_ROW_GAP },
    { "column-gap", CSS_PROP_COLUMN_GAP },
    { "justify-content", CSS_PROP_JUSTIFY_CONTENT },
    { "align-items", CSS_PROP_ALIGN_ITEMS },
    { "align-self", CSS_PROP_ALIGN_SELF },
    { "align-content", CSS_PROP_ALIGN_CONTENT },
    { "place-items", CSS_PROP_PLACE_ITEMS },
    { "grid-template-columns", CSS_PROP_GRID_TEMPLATE_COLUMNS },
    { "grid-template-rows", CSS_PROP_GRID_TEMPLATE_ROWS },
    { "grid-column", CSS_PROP_GRID_COLUMN },
    { "grid-row", CSS_PROP_GRID_ROW },
    { "width", CSS_PROP_WIDTH },
    { "height", CSS_PROP_HEIGHT },
    { "min-width", CSS_PROP_MIN_WIDTH },
    { "max-width", CSS_PROP_MAX_WIDTH },
    { "min-height", CSS_PROP_MIN_HEIGHT },
    { "max-height", CSS_PROP_MAX_HEIGHT },
    { "aspect-ratio", CSS_PROP_ASPECT_RATIO },
    { "box-sizing", CSS_PROP_BOX_SIZING },
    { "margin", CSS_PROP_MARGIN },
    { "margin-top", CSS_PROP_MARGIN_TOP },
    { "margin-right", CSS_PROP_MARGIN_RIGHT },
    { "margin-bottom", CSS_PROP_MARGIN_BOTTOM },
    { "margin-left", CSS_PROP_MARGIN_LEFT },
    { "padding", CSS_PROP_PADDING },
    { "padding-top", CSS_PROP_PADDING_TOP },
    { "padding-right", CSS_PROP_PADDING_RIGHT },
    { "padding-bottom", CSS_PROP_PADDING_BOTTOM },
    { "padding-left", CSS_PROP_PADDING_LEFT },
    { "position", CSS_PROP_POSITION },
    { "inset", CSS_PROP_INSET },
    { "top", CSS_PROP_TOP },
    { "right", CSS_PROP_RIGHT },
    { "bottom", CSS_PROP_BOTTOM },
    { "left", CSS_PROP_LEFT },
    { "z-index", CSS_PROP_Z_INDEX },
    { "overflow", CSS_PROP_OVERFLOW },
    { "overflow-x", CSS_PROP_OVERFLOW_X },
    { "overflow-y", CSS_PROP_OVERFLOW_Y },
    { "border", CSS_PROP_BORDER },
    { "border-top", CSS_PROP_BORDER_TOP },
    { "border-right", CSS_PROP_BORDER_RIGHT },
    { "border-bottom", CSS_PROP_BORDER_BOTTOM },
    { "border-left", CSS_PROP_BORDER_LEFT },
    { "border-width", CSS_PROP_BORDER_WIDTH },
    { "border-top-width", CSS_PROP_BORDER_TOP_WIDTH },
    { "border-right-width", CSS_PROP_BORDER_RIGHT_WIDTH },
    { "border-bottom-width", CSS_PROP_BORDER_BOTTOM_WIDTH },
    { "border-left-width", CSS_PROP_BORDER_LEFT_WIDTH },
    { "border-color", CSS_PROP_BORDER_COLOR },
    { "border-top-color", CSS_PROP_BORDER_TOP_COLOR },
    { "border-right-color", CSS_PROP_BORDER_RIGHT_COLOR },
    { "border-bottom-color", CSS_PROP_BORDER_BOTTOM_COLOR },
    { "border-left-color", CSS_PROP_BORDER_LEFT_COLOR },
    { "border-style", CSS_PROP_BORDER_STYLE },
    { "border-top-style", CSS_PROP_BORDER_TOP_STYLE },
    { "border-right-style", CSS_PROP_BORDER_RIGHT_STYLE },
    { "border-bottom-style", CSS_PROP_BORDER_BOTTOM_STYLE },
    { "border-left-style", CSS_PROP_BORDER_LEFT_STYLE },
    { "border-radius", CSS_PROP_BORDER_RADIUS },
    { "background", CSS_PROP_BACKGROUND },
    { "background-color", CSS_PROP_BACKGROUND_COLOR },
    { "background-image", CSS_PROP_BACKGROUND_IMAGE },
    { "box-shadow", CSS_PROP_BOX_SHADOW },
    { "outline", CSS_PROP_OUTLINE },
    { "outline-width", CSS_PROP_OUTLINE_WIDTH },
    { "outline-color", CSS_PROP_OUTLINE_COLOR },
    { "outline-style", CSS_PROP_OUTLINE_STYLE },
    { "outline-offset", CSS_PROP_OUTLINE_OFFSET },
    { "opacity", CSS_PROP_OPACITY },
    { "visibility", CSS_PROP_VISIBILITY },
    { "pointer-events", CSS_PROP_POINTER_EVENTS },
    { "cursor", CSS_PROP_CURSOR },
    { "backdrop-filter", CSS_PROP_BACKDROP_FILTER },
    { "color", CSS_PROP_COLOR },
    { "font", CSS_PROP_FONT },
    { "font-family", CSS_PROP_FONT_FAMILY },
    { "font-size", CSS_PROP_FONT_SIZE },
    { "font-weight", CSS_PROP_FONT_WEIGHT },
    { "font-style", CSS_PROP_FONT_STYLE },
    { "line-height", CSS_PROP_LINE_HEIGHT },
    { "letter-spacing", CSS_PROP_LETTER_SPACING },
    { "text-align", CSS_PROP_TEXT_ALIGN },
    { "white-space", CSS_PROP_WHITE_SPACE },
    { "text-overflow", CSS_PROP_TEXT_OVERFLOW },
    { "text-transform", CSS_PROP_TEXT_TRANSFORM },
    { "text-box", CSS_PROP_TEXT_BOX },
    { "text-box-trim", CSS_PROP_TEXT_BOX_TRIM },
    { "text-box-edge", CSS_PROP_TEXT_BOX_EDGE },
    { "transform", CSS_PROP_TRANSFORM },
    { "transform-origin", CSS_PROP_TRANSFORM_ORIGIN },
    { "transition", CSS_PROP_TRANSITION },
    { "transition-property", CSS_PROP_TRANSITION_PROPERTY },
    { "transition-duration", CSS_PROP_TRANSITION_DURATION },
    { "transition-timing-function", CSS_PROP_TRANSITION_TIMING_FUNCTION },
    { "transition-delay", CSS_PROP_TRANSITION_DELAY },
    { "animation", CSS_PROP_ANIMATION },
    { "animation-name", CSS_PROP_ANIMATION_NAME },
    { "animation-duration", CSS_PROP_ANIMATION_DURATION },
    { "animation-timing-function", CSS_PROP_ANIMATION_TIMING_FUNCTION },
    { "animation-delay", CSS_PROP_ANIMATION_DELAY },
    { "animation-iteration-count", CSS_PROP_ANIMATION_ITERATION_COUNT },
    { "animation-direction", CSS_PROP_ANIMATION_DIRECTION },
    { "animation-fill-mode", CSS_PROP_ANIMATION_FILL_MODE },
    { "animation-play-state", CSS_PROP_ANIMATION_PLAY_STATE }
};

enum css_prop_id css_lookup_prop(const char *name, size_t len) {
    if (!name || len == 0) return CSS_PROP_UNKNOWN;
    if (len >= 3 && name[0] == '-' && name[1] == '-') return CSS_PROP_CUSTOM;
    for (size_t i = 0; i < sizeof(prop_table) / sizeof(prop_table[0]); i++) {
        if (css_strcaseeq_n(name, len, prop_table[i].name))
            return prop_table[i].id;
    }
    return CSS_PROP_UNKNOWN;
}

struct css_parser {
    const char *src;
    size_t len;
    size_t pos;
    struct css_sheet *sheet;
    struct css_arena *arena;
    uint32_t next_order;
    int depth;
};

static inline bool p_eof(const struct css_parser *p) { return p->pos >= p->len; }
static inline char p_peek(const struct css_parser *p) { return p->pos < p->len ? p->src[p->pos] : '\0'; }
static inline char p_peek_at(const struct css_parser *p, size_t off) {
    return (p->pos + off < p->len) ? p->src[p->pos + off] : '\0';
}

static bool is_ident_char(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '-' || c == '_' || c >= 0x80;
}

static bool is_ws(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

static void skip_ws_comments(struct css_parser *p) {
    while (p->pos < p->len) {
        char c = p->src[p->pos];
        if (is_ws((unsigned char)c)) {
            p->pos++;
        } else if (c == '/' && p_peek_at(p, 1) == '*') {
            p->pos += 2;
            while (p->pos < p->len) {
                if (p->src[p->pos] == '*' && p_peek_at(p, 1) == '/') {
                    p->pos += 2;
                    break;
                }
                p->pos++;
            }
        } else {
            break;
        }
    }
}

static void skip_string(struct css_parser *p) {
    if (p_eof(p)) return;
    char quote = p->src[p->pos++];
    while (p->pos < p->len) {
        char c = p->src[p->pos++];
        if (c == '\\') {
            if (p->pos < p->len) p->pos++;
        } else if (c == quote || c == '\n') {
            break;
        }
    }
}

static void skip_balanced(struct css_parser *p) {
    if (p_eof(p)) return;
    char open = p->src[p->pos];
    char close = (open == '{') ? '}' : (open == '(') ? ')' : (open == '[') ? ']' : '\0';
    if (!close) { p->pos++; return; }
    p->pos++;
    int nest = 1;
    while (p->pos < p->len && nest > 0) {
        char c = p->src[p->pos];
        if (c == '\'' || c == '"') {
            skip_string(p);
        } else if (c == '/' && p_peek_at(p, 1) == '*') {
            skip_ws_comments(p);
        } else if (c == '\\') {
            p->pos += (p->pos + 1 < p->len) ? 2 : 1;
        } else if (c == open) {
            nest++; p->pos++;
        } else if (c == close) {
            nest--; p->pos++;
        } else {
            p->pos++;
        }
    }
}

static void skip_at_rule_unknown(struct css_parser *p) {
    while (p->pos < p->len) {
        char c = p->src[p->pos];
        if (c == '\'' || c == '"') {
            skip_string(p);
        } else if (c == '/' && p_peek_at(p, 1) == '*') {
            skip_ws_comments(p);
        } else if (c == ';') {
            p->pos++;
            return;
        } else if (c == '{') {
            skip_balanced(p);
            return;
        } else if (c == '}') {
            return;
        } else if (c == '(' || c == '[') {
            skip_balanced(p);
        } else {
            p->pos++;
        }
    }
}

static bool read_ident(struct css_parser *p, const char **start_out, size_t *len_out) {
    size_t start = p->pos;
    if (p_eof(p)) return false;
    while (p->pos < p->len) {
        char c = p->src[p->pos];
        if (c == '\\' && p->pos + 1 < p->len) {
            p->pos += 2;
        } else if (is_ident_char((unsigned char)c)) {
            p->pos++;
        } else {
            break;
        }
    }
    if (p->pos == start) return false;
    *start_out = p->src + start;
    *len_out = p->pos - start;
    return true;
}

static bool read_quoted_or_ident(struct css_parser *p, const char **out_str) {
    skip_ws_comments(p);
    if (p_eof(p)) return false;
    char c = p_peek(p);
    if (c == '\'' || c == '"') {
        char quote = p->src[p->pos++];
        char buf[512];
        size_t n = 0;
        while (p->pos < p->len) {
            char ch = p->src[p->pos++];
            if (ch == '\\' && p->pos < p->len) {
                char esc = p->src[p->pos++];
                if (n + 1 < sizeof(buf)) buf[n++] = esc;
            } else if (ch == quote || ch == '\n') {
                break;
            } else {
                if (n + 1 < sizeof(buf)) buf[n++] = ch;
            }
        }
        *out_str = css_arena_strndup(p->arena, buf, n);
        return *out_str != NULL;
    }
    const char *st = NULL;
    size_t sl = 0;
    if (!read_ident(p, &st, &sl)) return false;
    *out_str = css_arena_strndup(p->arena, st, sl);
    return *out_str != NULL;
}

static struct css_spec spec_add(struct css_spec x, struct css_spec y) {
    struct css_spec r;
    r.a = (uint16_t)((uint32_t)x.a + y.a > 65535u ? 65535u : x.a + y.a);
    r.b = (uint16_t)((uint32_t)x.b + y.b > 65535u ? 65535u : x.b + y.b);
    r.c = (uint16_t)((uint32_t)x.c + y.c > 65535u ? 65535u : x.c + y.c);
    return r;
}

static struct css_spec spec_max(struct css_spec x, struct css_spec y) {
    if (x.a != y.a) return x.a > y.a ? x : y;
    if (x.b != y.b) return x.b > y.b ? x : y;
    return x.c >= y.c ? x : y;
}

static struct css_spec compute_compound_spec(const struct css_compound *c) {
    struct css_spec s = { 0, 0, 0 };
    if (c->tag && !(c->tag[0] == '*' && c->tag[1] == '\0')) s.c++;
    if (c->id) s.a++;
    s.b = (uint16_t)(s.b + c->class_count + c->attr_count);
    uint32_t pm = c->pseudos;
    for (int bit = 0; bit < 10; bit++) {
        if (pm & (1u << bit)) s.b++;
    }
    for (const struct css_func_pseudo *fp = c->func_pseudos; fp; fp = fp->next) {
        if (fp->kind == CSS_FP_WHERE || !fp->args) continue;
        struct css_spec best = { 0, 0, 0 };
        for (uint8_t i = 0; i < fp->args->count; i++)
            best = spec_max(best, fp->args->items[i].spec);
        s = spec_add(s, best);
    }
    return s;
}

static struct css_spec compute_selector_spec(const struct css_selector *sel) {
    struct css_spec s = { 0, 0, 0 };
    for (uint8_t i = 0; i < sel->count; i++)
        s = spec_add(s, compute_compound_spec(&sel->parts[i]));
    return s;
}

static bool parse_nth_expr(const char *s, size_t len, int16_t *a_out, int16_t *b_out) {
    while (len > 0 && is_ws((unsigned char)*s)) { s++; len--; }
    while (len > 0 && is_ws((unsigned char)s[len - 1])) len--;
    if (len == 0) return false;
    if (css_strcaseeq_n(s, len, "odd")) { *a_out = 2; *b_out = 1; return true; }
    if (css_strcaseeq_n(s, len, "even")) { *a_out = 2; *b_out = 0; return true; }

    char buf[64];
    size_t n = 0;
    for (size_t i = 0; i < len && n + 1 < sizeof(buf); i++) {
        if (!is_ws((unsigned char)s[i])) buf[n++] = css_ascii_lower(s[i]);
    }
    buf[n] = '\0';
    char *np = strchr(buf, 'n');
    if (!np) {
        char *end = NULL;
        long b = strtol(buf, &end, 10);
        if (end == buf || *end != '\0') return false;
        *a_out = 0;
        *b_out = (int16_t)(b > 32767 ? 32767 : (b < -32768 ? -32768 : b));
        return true;
    }
    long a = 1;
    if (np == buf) {
        a = 1;
    } else if (np == buf + 1 && buf[0] == '+') {
        a = 1;
    } else if (np == buf + 1 && buf[0] == '-') {
        a = -1;
    } else {
        char *end = NULL;
        a = strtol(buf, &end, 10);
        if (end != np) return false;
    }
    long b = 0;
    if (np[1] != '\0') {
        char *end = NULL;
        b = strtol(np + 1, &end, 10);
        if (end == np + 1 || *end != '\0') return false;
    }
    *a_out = (int16_t)(a > 32767 ? 32767 : (a < -32768 ? -32768 : a));
    *b_out = (int16_t)(b > 32767 ? 32767 : (b < -32768 ? -32768 : b));
    return true;
}

static struct css_sel_list *parse_selector_list_str(struct css_parser *p,
    const char *text, size_t len, int nest_depth);

static bool parse_simple_selector_no_amp(struct css_parser *p,
    const char *text, size_t len, struct css_selector *out, int nest_depth) {
    if (nest_depth > CSS_MAX_NEST_DEPTH) return false;
    struct css_parser sp = { text, len, 0, p->sheet, p->arena, 0, nest_depth };
    struct css_compound parts[CSS_MAX_SEL_PARTS];
    uint8_t combs[CSS_MAX_SEL_PARTS];
    memset(parts, 0, sizeof(parts));
    memset(combs, 0, sizeof(combs));
    uint8_t count = 0;
    uint8_t pending_comb = CSS_COMB_NONE;

    skip_ws_comments(&sp);
    while (!p_eof(&sp)) {
        if (count >= CSS_MAX_SEL_PARTS) return false;
        struct css_compound *c = &parts[count];
        bool got_any = false;

        char ch = p_peek(&sp);
        if (ch == '*') {
            sp.pos++;
            c->tag = "*";
            got_any = true;
        } else if (is_ident_char((unsigned char)ch) && ch != '-') {
            const char *st = NULL; size_t sl = 0;
            if (read_ident(&sp, &st, &sl)) {
                c->tag = css_arena_strndup(p->arena, st, sl);
                if (!c->tag) return false;
                got_any = true;
            }
        }

        struct css_sel_attr attrs_tmp[8];
        uint8_t attr_n = 0;
        while (!p_eof(&sp)) {
            ch = p_peek(&sp);
            if (ch == '#') {
                sp.pos++;
                const char *st = NULL; size_t sl = 0;
                if (!read_ident(&sp, &st, &sl)) return false;
                c->id = css_arena_strndup(p->arena, st, sl);
                if (!c->id) return false;
                got_any = true;
            } else if (ch == '.') {
                sp.pos++;
                const char *st = NULL; size_t sl = 0;
                if (!read_ident(&sp, &st, &sl)) return false;
                if (c->class_count < 8) {
                    c->classes[c->class_count] = css_arena_strndup(p->arena, st, sl);
                    if (!c->classes[c->class_count]) return false;
                    c->class_count++;
                }
                got_any = true;
            } else if (ch == '[') {
                sp.pos++;
                skip_ws_comments(&sp);
                const char *an = NULL; size_t al = 0;
                if (!read_ident(&sp, &an, &al)) return false;
                struct css_sel_attr at;
                memset(&at, 0, sizeof(at));
                at.name = css_arena_strndup(p->arena, an, al);
                if (!at.name) return false;
                at.op = CSS_ATTR_EXISTS;
                skip_ws_comments(&sp);
                if (!p_eof(&sp) && p_peek(&sp) != ']') {
                    char opch = p_peek(&sp);
                    if (opch == '=') { at.op = CSS_ATTR_EQ; sp.pos++; }
                    else if (opch == '~' && p_peek_at(&sp, 1) == '=') { at.op = CSS_ATTR_WORD; sp.pos += 2; }
                    else if (opch == '^' && p_peek_at(&sp, 1) == '=') { at.op = CSS_ATTR_PREFIX; sp.pos += 2; }
                    else if (opch == '$' && p_peek_at(&sp, 1) == '=') { at.op = CSS_ATTR_SUFFIX; sp.pos += 2; }
                    else if (opch == '*' && p_peek_at(&sp, 1) == '=') { at.op = CSS_ATTR_SUBSTR; sp.pos += 2; }
                    else return false;
                    if (!read_quoted_or_ident(&sp, &at.val)) return false;
                    skip_ws_comments(&sp);
                    if (!p_eof(&sp) && (p_peek(&sp) == 'i' || p_peek(&sp) == 'I')) {
                        at.icase = true; sp.pos++;
                        skip_ws_comments(&sp);
                    } else if (!p_eof(&sp) && (p_peek(&sp) == 's' || p_peek(&sp) == 'S')) {
                        sp.pos++;
                        skip_ws_comments(&sp);
                    }
                }
                if (p_eof(&sp) || p_peek(&sp) != ']') return false;
                sp.pos++;
                if (attr_n < 8) attrs_tmp[attr_n++] = at;
                got_any = true;
            } else if (ch == ':') {
                sp.pos++;
                bool double_colon = false;
                if (!p_eof(&sp) && p_peek(&sp) == ':') {
                    double_colon = true;
                    sp.pos++;
                }
                const char *pn = NULL; size_t pl = 0;
                if (!read_ident(&sp, &pn, &pl)) return false;
                bool has_paren = (!p_eof(&sp) && p_peek(&sp) == '(');
                const char *arg_start = NULL;
                size_t arg_len = 0;
                if (has_paren) {
                    size_t open_pos = sp.pos;
                    skip_balanced(&sp);
                    if (sp.pos > open_pos + 1 && sp.src[sp.pos - 1] == ')') {
                        arg_start = sp.src + open_pos + 1;
                        arg_len = sp.pos - open_pos - 2;
                    }
                }
                if (double_colon) {
                    c->pseudos |= CSS_P_NEVER_MATCH;
                } else if (!has_paren) {
                    if (css_strcaseeq_n(pn, pl, "root")) c->pseudos |= CSS_P_ROOT;
                    else if (css_strcaseeq_n(pn, pl, "hover")) c->pseudos |= CSS_P_HOVER;
                    else if (css_strcaseeq_n(pn, pl, "active")) c->pseudos |= CSS_P_ACTIVE;
                    else if (css_strcaseeq_n(pn, pl, "focus")) c->pseudos |= CSS_P_FOCUS;
                    else if (css_strcaseeq_n(pn, pl, "focus-within")) c->pseudos |= CSS_P_FOCUS_WITHIN;
                    else if (css_strcaseeq_n(pn, pl, "first-child")) c->pseudos |= CSS_P_FIRST_CHILD;
                    else if (css_strcaseeq_n(pn, pl, "last-child")) c->pseudos |= CSS_P_LAST_CHILD;
                    else if (css_strcaseeq_n(pn, pl, "only-child")) c->pseudos |= CSS_P_ONLY_CHILD;
                    else if (css_strcaseeq_n(pn, pl, "empty")) c->pseudos |= CSS_P_EMPTY;
                    else c->pseudos |= CSS_P_NEVER_MATCH;
                } else {
                    if (css_strcaseeq_n(pn, pl, "nth-child")) {
                        if (!arg_start || !parse_nth_expr(arg_start, arg_len, &c->nth_a, &c->nth_b))
                            return false;
                        c->pseudos |= CSS_P_NTH_CHILD;
                    } else if (css_strcaseeq_n(pn, pl, "not") ||
                               css_strcaseeq_n(pn, pl, "is") ||
                               css_strcaseeq_n(pn, pl, "where")) {
                        struct css_sel_list *sub = arg_start ?
                            parse_selector_list_str(p, arg_start, arg_len, nest_depth + 1) : NULL;
                        if (!sub || sub->count == 0) return false;
                        struct css_func_pseudo *fp = css_arena_alloc(p->arena, sizeof(*fp));
                        if (!fp) return false;
                        fp->kind = css_strcaseeq_n(pn, pl, "not") ? CSS_FP_NOT :
                                   css_strcaseeq_n(pn, pl, "is") ? CSS_FP_IS : CSS_FP_WHERE;
                        fp->args = sub;
                        fp->next = c->func_pseudos;
                        c->func_pseudos = fp;
                    } else {
                        c->pseudos |= CSS_P_NEVER_MATCH;
                    }
                }
                got_any = true;
            } else {
                break;
            }
        }

        if (!got_any) return false;
        if (attr_n > 0) {
            c->attrs = css_arena_alloc(p->arena, attr_n * sizeof(*c->attrs));
            if (!c->attrs) return false;
            memcpy(c->attrs, attrs_tmp, attr_n * sizeof(*c->attrs));
            c->attr_count = attr_n;
        }
        combs[count] = pending_comb;
        count++;

        size_t before_ws = sp.pos;
        skip_ws_comments(&sp);
        bool had_ws = (sp.pos > before_ws);
        if (p_eof(&sp)) break;
        char comb_ch = p_peek(&sp);
        if (comb_ch == '>') { pending_comb = CSS_COMB_CHILD; sp.pos++; skip_ws_comments(&sp); }
        else if (comb_ch == '+') { pending_comb = CSS_COMB_NEXT_SIB; sp.pos++; skip_ws_comments(&sp); }
        else if (comb_ch == '~') { pending_comb = CSS_COMB_SUB_SIB; sp.pos++; skip_ws_comments(&sp); }
        else if (had_ws) { pending_comb = CSS_COMB_DESCENDANT; }
        else return false;
        if (p_eof(&sp)) return false;
    }

    if (count == 0) return false;
    out->parts = css_arena_alloc(p->arena, count * sizeof(*out->parts));
    out->combs = css_arena_alloc(p->arena, count * sizeof(*out->combs));
    if (!out->parts || !out->combs) return false;
    memcpy(out->parts, parts, count * sizeof(*out->parts));
    memcpy(out->combs, combs, count * sizeof(*out->combs));
    out->count = count;
    out->spec = compute_selector_spec(out);
    return true;
}

static size_t split_selector_raw(const char *text, size_t len,
    const char **starts, size_t *lens, size_t cap) {
    size_t n = 0;
    size_t seg_start = 0;
    int parens = 0, brackets = 0;
    for (size_t i = 0; i <= len; i++) {
        char c = (i < len) ? text[i] : ',';
        if (i < len && (c == '\'' || c == '"')) {
            char q = c; i++;
            while (i < len && text[i] != q) {
                if (text[i] == '\\' && i + 1 < len) i++;
                i++;
            }
            continue;
        }
        if (i + 1 < len && c == '/' && text[i + 1] == '*') {
            i += 2;
            while (i + 1 < len && !(text[i] == '*' && text[i + 1] == '/')) i++;
            if (i + 1 < len) i++;
            continue;
        }
        if (c == '(') parens++;
        else if (c == ')' && parens > 0) parens--;
        else if (c == '[') brackets++;
        else if (c == ']' && brackets > 0) brackets--;
        else if (c == ',' && parens == 0 && brackets == 0) {
            size_t a = seg_start, b = i;
            while (a < b && is_ws((unsigned char)text[a])) a++;
            while (b > a && is_ws((unsigned char)text[b - 1])) b--;
            if (b > a && n < cap) {
                starts[n] = text + a;
                lens[n] = b - a;
                n++;
            }
            seg_start = i + 1;
        }
    }
    return n;
}

static struct css_sel_list *parse_selector_list_str(struct css_parser *p,
    const char *text, size_t len, int nest_depth) {
    const char *starts[CSS_MAX_SEL_LIST];
    size_t lens[CSS_MAX_SEL_LIST];
    size_t raw_n = split_selector_raw(text, len, starts, lens, CSS_MAX_SEL_LIST);
    if (raw_n == 0) return NULL;
    struct css_selector tmp[CSS_MAX_SEL_LIST];
    uint8_t ok_n = 0;
    for (size_t i = 0; i < raw_n; i++) {
        if (parse_simple_selector_no_amp(p, starts[i], lens[i], &tmp[ok_n], nest_depth))
            ok_n++;
    }
    if (ok_n == 0) return NULL;
    struct css_sel_list *list = css_arena_alloc(p->arena, sizeof(*list));
    if (!list) return NULL;
    list->items = css_arena_alloc(p->arena, ok_n * sizeof(*list->items));
    if (!list->items) return NULL;
    memcpy(list->items, tmp, ok_n * sizeof(*list->items));
    list->count = ok_n;
    return list;
}

struct raw_sel_list {
    const char *s[CSS_MAX_SEL_LIST];
    size_t l[CSS_MAX_SEL_LIST];
    size_t n;
};

static bool raw_sel_contains_amp(const char *s, size_t len) {
    int parens = 0, brackets = 0;
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (c == '\'' || c == '"') {
            char q = c; i++;
            while (i < len && s[i] != q) { if (s[i] == '\\' && i + 1 < len) i++; i++; }
            continue;
        }
        if (c == '(') parens++;
        else if (c == ')' && parens > 0) parens--;
        else if (c == '[') brackets++;
        else if (c == ']' && brackets > 0) brackets--;
        else if (c == '&' && parens == 0 && brackets == 0) return true;
    }
    return false;
}

static void expand_nested_raw(struct css_parser *p,
    const struct raw_sel_list *parent,
    const char *child_text, size_t child_len,
    struct raw_sel_list *out) {
    out->n = 0;
    const char *cstarts[CSS_MAX_SEL_LIST];
    size_t clens[CSS_MAX_SEL_LIST];
    size_t cn = split_selector_raw(child_text, child_len, cstarts, clens, CSS_MAX_SEL_LIST);
    if (!parent || parent->n == 0) {
        for (size_t i = 0; i < cn && out->n < CSS_MAX_SEL_LIST; i++) {
            out->s[out->n] = cstarts[i];
            out->l[out->n] = clens[i];
            out->n++;
        }
        return;
    }
    char buf[1024];
    for (size_t pi = 0; pi < parent->n && out->n < CSS_MAX_SEL_LIST; pi++) {
        for (size_t ci = 0; ci < cn && out->n < CSS_MAX_SEL_LIST; ci++) {
            const char *ps = parent->s[pi];
            size_t pl = parent->l[pi];
            const char *cs = cstarts[ci];
            size_t cl = clens[ci];
            size_t w = 0;
            if (raw_sel_contains_amp(cs, cl)) {
                int parens = 0, brackets = 0;
                for (size_t k = 0; k < cl; k++) {
                    char c = cs[k];
                    if (c == '\'' || c == '"') {
                        char q = c;
                        if (w + 1 < sizeof(buf)) buf[w++] = c;
                        k++;
                        while (k < cl) {
                            if (w + 1 < sizeof(buf)) buf[w++] = cs[k];
                            if (cs[k] == '\\' && k + 1 < cl) {
                                k++;
                                if (w + 1 < sizeof(buf)) buf[w++] = cs[k];
                            } else if (cs[k] == q) break;
                            k++;
                        }
                        continue;
                    }
                    if (c == '(') parens++;
                    else if (c == ')' && parens > 0) parens--;
                    else if (c == '[') brackets++;
                    else if (c == ']' && brackets > 0) brackets--;
                    if (c == '&' && parens == 0 && brackets == 0) {
                        if (w + pl < sizeof(buf)) {
                            memcpy(buf + w, ps, pl);
                            w += pl;
                        }
                    } else {
                        if (w + 1 < sizeof(buf)) buf[w++] = c;
                    }
                }
            } else {

                if (w + pl + 1 + cl < sizeof(buf)) {
                    memcpy(buf + w, ps, pl); w += pl;
                    buf[w++] = ' ';
                    memcpy(buf + w, cs, cl); w += cl;
                }
            }
            if (w > 0) {
                char *dup = css_arena_strndup(p->arena, buf, w);
                if (dup) {
                    out->s[out->n] = dup;
                    out->l[out->n] = w;
                    out->n++;
                }
            }
        }
    }
}

static struct css_media_query *parse_media_query_str(struct css_parser *p,
    const char *text, size_t len) {

    const char *parts[8];
    size_t plens[8];
    size_t pn = split_selector_raw(text, len, parts, plens, 8);
    if (pn == 0) return NULL;
    struct css_media_query *head = NULL, *tail = NULL;
    for (size_t i = 0; i < pn; i++) {
        struct css_media_query *mq = css_arena_alloc(p->arena, sizeof(*mq));
        if (!mq) return head;
        memset(mq, 0, sizeof(*mq));
        struct css_parser mp = { parts[i], plens[i], 0, p->sheet, p->arena, 0, 0 };
        skip_ws_comments(&mp);

        const char *id = NULL; size_t idl = 0;
        size_t save = mp.pos;
        if (read_ident(&mp, &id, &idl)) {
            if (css_strcaseeq_n(id, idl, "not")) {
                mq->negated_all = true;
            } else if (css_strcaseeq_n(id, idl, "only") ||
                       css_strcaseeq_n(id, idl, "all") ||
                       css_strcaseeq_n(id, idl, "screen")) {

            } else if (css_strcaseeq_n(id, idl, "print")) {
                mq->conds[mq->count++] = (struct css_media_cond){ CSS_MF_ALWAYS_FALSE, false, 0 };
            } else {
                mp.pos = save;
            }
        }
        while (!p_eof(&mp)) {
            skip_ws_comments(&mp);
            if (p_eof(&mp)) break;
            if (p_peek(&mp) == '(') {
                size_t open = mp.pos;
                skip_balanced(&mp);
                if (mp.pos <= open + 2 || mp.src[mp.pos - 1] != ')') continue;
                const char *inner = mp.src + open + 1;
                size_t ilen = mp.pos - open - 2;
                struct css_parser fp = { inner, ilen, 0, p->sheet, p->arena, 0, 0 };
                skip_ws_comments(&fp);
                const char *fn = NULL; size_t fl = 0;
                if (!read_ident(&fp, &fn, &fl)) continue;
                skip_ws_comments(&fp);
                struct css_media_cond cond = { CSS_MF_ALWAYS_FALSE, false, 0 };
                if (!p_eof(&fp) && p_peek(&fp) == ':') {
                    fp.pos++;
                    skip_ws_comments(&fp);
                    const char *vs = fp.src + fp.pos;
                    size_t vl = fp.len - fp.pos;
                    while (vl > 0 && is_ws((unsigned char)vs[vl - 1])) vl--;
                    if (css_strcaseeq_n(fn, fl, "min-width")) {
                        cond.feat = CSS_MF_MIN_WIDTH;
                        cond.value = (float)strtod(vs, NULL);
                    } else if (css_strcaseeq_n(fn, fl, "max-width")) {
                        cond.feat = CSS_MF_MAX_WIDTH;
                        cond.value = (float)strtod(vs, NULL);
                    } else if (css_strcaseeq_n(fn, fl, "orientation")) {
                        if (css_strcaseeq_n(vs, vl, "landscape")) cond.feat = CSS_MF_ORIENTATION_LANDSCAPE;
                        else if (css_strcaseeq_n(vs, vl, "portrait")) cond.feat = CSS_MF_ORIENTATION_PORTRAIT;
                    } else if (css_strcaseeq_n(fn, fl, "prefers-color-scheme")) {
                        if (css_strcaseeq_n(vs, vl, "dark")) cond.feat = CSS_MF_PREFERS_DARK;
                        else if (css_strcaseeq_n(vs, vl, "light")) cond.feat = CSS_MF_PREFERS_LIGHT;
                    } else if (css_strcaseeq_n(fn, fl, "prefers-reduced-motion")) {
                        if (css_strcaseeq_n(vs, vl, "reduce")) cond.feat = CSS_MF_REDUCED_MOTION;
                        else if (css_strcaseeq_n(vs, vl, "no-preference")) cond.feat = CSS_MF_NO_PREF_MOTION;
                    }
                } else {
                    if (css_strcaseeq_n(fn, fl, "prefers-reduced-motion"))
                        cond.feat = CSS_MF_REDUCED_MOTION;
                }
                if (mq->count < CSS_MAX_MEDIA_CONDS) mq->conds[mq->count++] = cond;
            } else {
                const char *kw = NULL; size_t kwl = 0;
                if (!read_ident(&mp, &kw, &kwl)) mp.pos++;
            }
        }
        if (!head) head = tail = mq;
        else { tail->or_next = mq; tail = mq; }
    }
    return head;
}

static struct css_media_query *combine_media(struct css_parser *p,
    struct css_media_query *outer, struct css_media_query *inner) {
    if (!outer) return inner;
    if (!inner) return outer;

    struct css_media_query *res = css_arena_alloc(p->arena, sizeof(*res));
    if (!res) return inner;
    *res = *outer;
    res->or_next = NULL;
    for (uint8_t i = 0; i < inner->count && res->count < CSS_MAX_MEDIA_CONDS; i++)
        res->conds[res->count++] = inner->conds[i];
    return res;
}

bool css_eval_media(const struct css_media_query *mq, const struct css_media *media) {
    if (!mq) return true;
    for (const struct css_media_query *q = mq; q; q = q->or_next) {
        bool all_ok = true;
        for (uint8_t i = 0; i < q->count && all_ok; i++) {
            const struct css_media_cond *c = &q->conds[i];
            bool ok = false;
            switch (c->feat) {
            case CSS_MF_ALWAYS_TRUE:  ok = true; break;
            case CSS_MF_ALWAYS_FALSE: ok = false; break;
            case CSS_MF_MIN_WIDTH:    ok = media->width >= (double)c->value; break;
            case CSS_MF_MAX_WIDTH:    ok = media->width <= (double)c->value; break;
            case CSS_MF_ORIENTATION_LANDSCAPE: ok = media->width >= media->height; break;
            case CSS_MF_ORIENTATION_PORTRAIT:  ok = media->height > media->width; break;
            case CSS_MF_PREFERS_DARK:  ok = media->dark; break;
            case CSS_MF_PREFERS_LIGHT: ok = !media->dark; break;
            case CSS_MF_REDUCED_MOTION: ok = media->reduced_motion; break;
            case CSS_MF_NO_PREF_MOTION: ok = !media->reduced_motion; break;
            }
            if (c->negated) ok = !ok;
            if (!ok) all_ok = false;
        }
        if (q->negated_all) all_ok = !all_ok;
        if (all_ok) return true;
    }
    return false;
}

static void sheet_note_layer(struct css_sheet *sh, const char *layer) {
    if (!layer || !*layer) return;
    for (uint8_t i = 0; i < sh->declared_layer_count; i++) {
        if (strcmp(sh->declared_layers[i], layer) == 0) return;
    }
    if (sh->declared_layer_count < CSS_MAX_LAYERS)
        sh->declared_layers[sh->declared_layer_count++] = layer;
}

static bool sheet_push_rule(struct css_sheet *sh, const struct css_rule *r) {
    if (sh->rule_count >= CSS_MAX_RULES) {
        sh->stats.rules_dropped++;
        return false;
    }
    if (sh->rule_count >= sh->rule_cap) {
        uint32_t ncap = sh->rule_cap ? sh->rule_cap * 2u : 64u;
        if (ncap > CSS_MAX_RULES) ncap = CSS_MAX_RULES;
        struct css_rule *nr = realloc(sh->rules, ncap * sizeof(*nr));
        if (!nr) { sh->stats.rules_dropped++; return false; }
        sh->rules = nr;
        sh->rule_cap = ncap;
    }
    sh->rules[sh->rule_count++] = *r;
    sh->stats.rules_kept++;
    return true;
}

static bool sheet_push_keyframes(struct css_sheet *sh, const struct css_keyframes *kf) {
    if (sh->kf_count >= CSS_MAX_KEYFRAMES) return false;
    if (sh->kf_count >= sh->kf_cap) {
        uint16_t ncap = sh->kf_cap ? (uint16_t)(sh->kf_cap * 2u) : 16u;
        if (ncap > CSS_MAX_KEYFRAMES) ncap = CSS_MAX_KEYFRAMES;
        struct css_keyframes *nk = realloc(sh->keyframes, ncap * sizeof(*nk));
        if (!nk) return false;
        sh->keyframes = nk;
        sh->kf_cap = ncap;
    }
    sh->keyframes[sh->kf_count++] = *kf;
    sh->stats.keyframes_kept++;
    return true;
}

static bool parse_one_decl(struct css_parser *p, struct css_decl *out,
    struct css_stats *stats) {
    skip_ws_comments(p);
    if (p_eof(p) || p_peek(p) == '}') return false;
    const char *pname = NULL;
    size_t plen = 0;
    if (!read_ident(p, &pname, &plen)) {

        while (!p_eof(p) && p_peek(p) != ';' && p_peek(p) != '}') {
            if (p_peek(p) == '{' || p_peek(p) == '(' || p_peek(p) == '[') skip_balanced(p);
            else if (p_peek(p) == '\'' || p_peek(p) == '"') skip_string(p);
            else p->pos++;
        }
        if (!p_eof(p) && p_peek(p) == ';') p->pos++;
        if (stats) stats->decls_dropped++;
        return false;
    }
    skip_ws_comments(p);
    if (p_eof(p) || p_peek(p) != ':') {
        while (!p_eof(p) && p_peek(p) != ';' && p_peek(p) != '}') {
            if (p_peek(p) == '{' || p_peek(p) == '(' || p_peek(p) == '[') skip_balanced(p);
            else if (p_peek(p) == '\'' || p_peek(p) == '"') skip_string(p);
            else p->pos++;
        }
        if (!p_eof(p) && p_peek(p) == ';') p->pos++;
        if (stats) stats->decls_dropped++;
        return false;
    }
    p->pos++;
    skip_ws_comments(p);

    size_t val_start = p->pos;
    size_t val_end = val_start;
    bool has_comments = false;
    while (!p_eof(p)) {
        char c = p_peek(p);
        if (c == ';' || c == '}') break;
        if (c == '\'' || c == '"') { skip_string(p); val_end = p->pos; }
        else if (c == '(' || c == '[' || c == '{') { skip_balanced(p); val_end = p->pos; }
        else if (c == '/' && p_peek_at(p, 1) == '*') { has_comments = true; skip_ws_comments(p); }
        else { p->pos++; val_end = p->pos; }
    }
    if (!p_eof(p) && p_peek(p) == ';') p->pos++;

    while (val_end > val_start && is_ws((unsigned char)p->src[val_end - 1])) val_end--;
    size_t vlen = val_end - val_start;
    const char *vptr = p->src + val_start;

    char clean_buf[2048];
    if (has_comments && vlen < sizeof(clean_buf)) {
        size_t w = 0;
        size_t k = 0;
        while (k < vlen) {
            if (vptr[k] == '/' && k + 1 < vlen && vptr[k + 1] == '*') {
                k += 2;
                while (k + 1 < vlen && !(vptr[k] == '*' && vptr[k + 1] == '/')) k++;
                k = (k + 1 < vlen) ? k + 2 : vlen;
                if (w > 0 && clean_buf[w - 1] != ' ') clean_buf[w++] = ' ';
            } else {
                clean_buf[w++] = vptr[k++];
            }
        }
        while (w > 0 && is_ws((unsigned char)clean_buf[w - 1])) w--;
        vptr = clean_buf;
        vlen = w;
    }

    bool important = false;
    if (vlen >= 10) {
        size_t k = vlen;
        if (css_strcaseeq_n(vptr + k - 9, 9, "important")) {
            size_t j = k - 9;
            while (j > 0 && is_ws((unsigned char)vptr[j - 1])) j--;
            if (j > 0 && vptr[j - 1] == '!') {
                important = true;
                j--;
                while (j > 0 && is_ws((unsigned char)vptr[j - 1])) j--;
                vlen = j;
            }
        }
    }

    if (vlen == 0) {
        if (stats) stats->decls_dropped++;
        return false;
    }

    enum css_prop_id pid = css_lookup_prop(pname, plen);
    if (pid == CSS_PROP_UNKNOWN) {
        if (stats) {
            stats->unsupported_props++;
            stats->decls_dropped++;
        }
        return false;
    }
    if (vlen > 65535u) vlen = 65535u;
    memset(out, 0, sizeof(*out));
    out->prop = (uint16_t)pid;
    out->important = important;
    if (pid == CSS_PROP_CUSTOM) {
        if (plen > 65535u) plen = 65535u;
        out->name = css_arena_strndup(p->arena, pname, plen);
        out->name_len = (uint16_t)plen;
        if (!out->name) return false;
    }
    out->val = css_arena_strndup(p->arena, vptr, vlen);
    out->val_len = (uint16_t)vlen;
    if (!out->val) return false;
    if (stats) stats->decls_kept++;
    return true;
}

size_t css_parse_inline_decls(const char *css, size_t len,
    struct css_decl *out, size_t cap, struct css_arena *scratch) {
    if (!css || len == 0 || cap == 0) return 0;
    struct css_parser p = { css, len, 0, NULL, scratch, 0, 0 };
    size_t count = 0;
    while (!p_eof(&p) && count < cap) {
        skip_ws_comments(&p);
        if (p_eof(&p)) break;
        if (p_peek(&p) == ';' || p_peek(&p) == '}') { p.pos++; continue; }
        size_t before = p.pos;
        struct css_decl d;
        if (parse_one_decl(&p, &d, NULL)) out[count++] = d;
        if (p.pos == before && !p_eof(&p)) p.pos++;
    }
    return count;
}

static bool looks_like_nested_rule(const struct css_parser *p) {
    if (p_eof(p)) return false;
    char c = p_peek(p);
    if (c == '&' || c == '.' || c == '#' || c == '[' || c == '*' ||
        c == '>' || c == '+' || c == '~' || c == ':')
        return true;
    size_t i = p->pos;
    int parens = 0, brackets = 0;
    while (i < p->len) {
        char ch = p->src[i];
        if (ch == '\'' || ch == '"') {
            char q = ch; i++;
            while (i < p->len && p->src[i] != q) {
                if (p->src[i] == '\\' && i + 1 < p->len) i++;
                i++;
            }
            if (i < p->len) i++;
            continue;
        }
        if (ch == '/' && i + 1 < p->len && p->src[i + 1] == '*') {
            i += 2;
            while (i + 1 < p->len && !(p->src[i] == '*' && p->src[i + 1] == '/')) i++;
            i = (i + 1 < p->len) ? i + 2 : p->len;
            continue;
        }
        if (ch == '(') parens++;
        else if (ch == ')' && parens > 0) parens--;
        else if (ch == '[') brackets++;
        else if (ch == ']' && brackets > 0) brackets--;
        else if (parens == 0 && brackets == 0) {
            if (ch == '{') return true;
            if (ch == ';' || ch == '}') return false;
        }
        i++;
    }
    return false;
}

static void parse_keyframes_rule(struct css_parser *p, const char *layer) {
    skip_ws_comments(p);
    const char *kname = NULL;
    if (!read_quoted_or_ident(p, &kname)) {
        skip_at_rule_unknown(p);
        return;
    }
    skip_ws_comments(p);
    if (p_eof(p) || p_peek(p) != '{') {
        skip_at_rule_unknown(p);
        return;
    }
    p->pos++;
    struct css_keyframes kf;
    memset(&kf, 0, sizeof(kf));
    kf.name = kname;
    kf.layer = layer;
    kf.order = ++p->next_order;

    while (!p_eof(p)) {
        skip_ws_comments(p);
        if (p_eof(p)) break;
        if (p_peek(p) == '}') { p->pos++; break; }

        size_t s_start = p->pos;
        while (!p_eof(p) && p_peek(p) != '{' && p_peek(p) != '}') p->pos++;
        size_t s_end = p->pos;
        if (p_eof(p) || p_peek(p) != '{') {
            if (!p_eof(p) && p_peek(p) == '}') p->pos++;
            break;
        }
        p->pos++;

        struct css_decl decls[64];
        uint16_t dcount = 0;
        while (!p_eof(p)) {
            skip_ws_comments(p);
            if (p_eof(p)) break;
            if (p_peek(p) == '}') { p->pos++; break; }
            if (p_peek(p) == ';') { p->pos++; continue; }
            size_t before = p->pos;
            struct css_decl d;
            if (parse_one_decl(p, &d, &p->sheet->stats) && dcount < 64)
                decls[dcount++] = d;
            if (p->pos == before && !p_eof(p)) p->pos++;
        }
        struct css_decl *stored = NULL;
        if (dcount > 0) {
            stored = css_arena_alloc(p->arena, dcount * sizeof(*stored));
            if (stored) memcpy(stored, decls, dcount * sizeof(*stored));
        }

        const char *st_s[8]; size_t st_l[8];
        size_t st_n = split_selector_raw(p->src + s_start, s_end - s_start, st_s, st_l, 8);
        for (size_t i = 0; i < st_n && kf.stop_count < CSS_MAX_KF_STOPS; i++) {
            float off = -1.0f;
            if (css_strcaseeq_n(st_s[i], st_l[i], "from")) off = 0.0f;
            else if (css_strcaseeq_n(st_s[i], st_l[i], "to")) off = 1.0f;
            else {
                char *end = NULL;
                double v = strtod(st_s[i], &end);
                if (end > st_s[i] && end < st_s[i] + st_l[i] && *end == '%')
                    off = (float)(v / 100.0);
            }
            if (off >= 0.0f && off <= 1.0f && stored) {
                kf.stops[kf.stop_count].offset = off;
                kf.stops[kf.stop_count].decls = stored;
                kf.stops[kf.stop_count].decl_count = dcount;
                kf.stop_count++;
            }
        }
    }

    for (uint8_t i = 1; i < kf.stop_count; i++) {
        struct css_kf_stop key = kf.stops[i];
        int j = (int)i - 1;
        while (j >= 0 && kf.stops[j].offset > key.offset) {
            kf.stops[j + 1] = kf.stops[j];
            j--;
        }
        kf.stops[j + 1] = key;
    }
    if (kf.stop_count > 0) sheet_push_keyframes(p->sheet, &kf);
}

static void parse_block_contents(struct css_parser *p,
    const struct raw_sel_list *parent_sels,
    const char *layer,
    struct css_media_query *media,
    bool inside_style_rule);

static void parse_at_rule(struct css_parser *p,
    const struct raw_sel_list *parent_sels,
    const char *layer,
    struct css_media_query *media) {
    p->pos++;
    const char *aname = NULL;
    size_t alen = 0;
    if (!read_ident(p, &aname, &alen)) {
        skip_at_rule_unknown(p);
        return;
    }
    if (css_strcaseeq_n(aname, alen, "layer")) {
        skip_ws_comments(p);
        size_t hdr_start = p->pos;
        while (!p_eof(p) && p_peek(p) != '{' && p_peek(p) != ';' && p_peek(p) != '}') p->pos++;
        size_t hdr_end = p->pos;
        if (p_eof(p)) return;
        if (p_peek(p) == ';') {
            p->pos++;

            const char *ls[CSS_MAX_LAYERS]; size_t ll[CSS_MAX_LAYERS];
            size_t ln = split_selector_raw(p->src + hdr_start, hdr_end - hdr_start, ls, ll, CSS_MAX_LAYERS);
            for (size_t i = 0; i < ln; i++) {
                char *name = css_arena_strndup(p->arena, ls[i], ll[i]);
                if (name) sheet_note_layer(p->sheet, name);
            }
            return;
        }
        if (p_peek(p) == '{') {
            p->pos++;
            while (hdr_end > hdr_start && is_ws((unsigned char)p->src[hdr_end - 1])) hdr_end--;
            const char *sub_layer = layer;
            if (hdr_end > hdr_start) {
                if (layer && *layer) {
                    char buf[256];
                    int n = snprintf(buf, sizeof(buf), "%s.%.*s", layer, (int)(hdr_end - hdr_start), p->src + hdr_start);
                    sub_layer = (n > 0) ? css_arena_strndup(p->arena, buf, (size_t)n) : layer;
                } else {
                    sub_layer = css_arena_strndup(p->arena, p->src + hdr_start, hdr_end - hdr_start);
                }
                if (sub_layer) sheet_note_layer(p->sheet, sub_layer);
            }
            if (p->depth < CSS_MAX_NEST_DEPTH) {
                p->depth++;
                parse_block_contents(p, parent_sels, sub_layer, media, parent_sels != NULL);
                p->depth--;
            } else {
                int nest = 1;
                while (!p_eof(p) && nest > 0) {
                    if (p_peek(p) == '{') nest++;
                    else if (p_peek(p) == '}') nest--;
                    p->pos++;
                }
            }
            return;
        }
        return;
    }
    if (css_strcaseeq_n(aname, alen, "media")) {
        skip_ws_comments(p);
        size_t q_start = p->pos;
        while (!p_eof(p) && p_peek(p) != '{' && p_peek(p) != ';' && p_peek(p) != '}') {
            if (p_peek(p) == '(') skip_balanced(p);
            else if (p_peek(p) == '\'' || p_peek(p) == '"') skip_string(p);
            else p->pos++;
        }
        size_t q_end = p->pos;
        if (p_eof(p) || p_peek(p) != '{') {
            if (!p_eof(p) && p_peek(p) == ';') p->pos++;
            return;
        }
        p->pos++;
        struct css_media_query *mq = parse_media_query_str(p, p->src + q_start, q_end - q_start);
        struct css_media_query *combined = combine_media(p, media, mq);
        if (p->depth < CSS_MAX_NEST_DEPTH) {
            p->depth++;
            parse_block_contents(p, parent_sels, layer, combined, parent_sels != NULL);
            p->depth--;
        } else {
            int nest = 1;
            while (!p_eof(p) && nest > 0) {
                if (p_peek(p) == '{') nest++;
                else if (p_peek(p) == '}') nest--;
                p->pos++;
            }
        }
        return;
    }
    if (css_strcaseeq_n(aname, alen, "keyframes") ||
        css_strcaseeq_n(aname, alen, "-webkit-keyframes")) {
        parse_keyframes_rule(p, layer);
        return;
    }

    skip_at_rule_unknown(p);
}

static void parse_style_rule(struct css_parser *p,
    const struct raw_sel_list *parent_sels,
    const char *layer,
    struct css_media_query *media) {
    size_t sel_start = p->pos;
    int parens = 0, brackets = 0;
    while (!p_eof(p)) {
        char c = p_peek(p);
        if (c == '\'' || c == '"') { skip_string(p); continue; }
        if (c == '/' && p_peek_at(p, 1) == '*') { skip_ws_comments(p); continue; }
        if (c == '(') { parens++; p->pos++; }
        else if (c == ')') { if (parens > 0) parens--; p->pos++; }
        else if (c == '[') { brackets++; p->pos++; }
        else if (c == ']') { if (brackets > 0) brackets--; p->pos++; }
        else if (c == '{' && parens == 0 && brackets == 0) break;
        else if ((c == '}' || c == ';') && parens == 0 && brackets == 0) {

            if (c == ';') p->pos++;
            p->sheet->stats.rules_dropped++;
            return;
        } else {
            p->pos++;
        }
    }
    size_t sel_end = p->pos;
    if (p_eof(p) || p_peek(p) != '{') {
        p->sheet->stats.rules_dropped++;
        return;
    }
    p->pos++;

    if (p->depth >= CSS_MAX_NEST_DEPTH) {
        int nest = 1;
        while (!p_eof(p) && nest > 0) {
            char c = p_peek(p);
            if (c == '\'' || c == '"') skip_string(p);
            else if (c == '{') { nest++; p->pos++; }
            else if (c == '}') { nest--; p->pos++; }
            else p->pos++;
        }
        p->sheet->stats.rules_dropped++;
        return;
    }

    struct raw_sel_list expanded;
    expand_nested_raw(p, parent_sels, p->src + sel_start, sel_end - sel_start, &expanded);

    p->depth++;
    parse_block_contents(p, &expanded, layer, media, true);
    p->depth--;
}

static void parse_block_contents(struct css_parser *p,
    const struct raw_sel_list *parent_sels,
    const char *layer,
    struct css_media_query *media,
    bool inside_style_rule) {
    struct css_decl decls[128];
    uint16_t dcount = 0;

    while (!p_eof(p)) {
        skip_ws_comments(p);
        if (p_eof(p)) break;
        char c = p_peek(p);
        if (c == '}') {
            p->pos++;
            if (inside_style_rule || p->depth > 0) break;
            continue;
        }
        if (c == ';') {
            p->pos++;
            continue;
        }
        size_t before = p->pos;
        if (c == '@') {
            parse_at_rule(p, parent_sels, layer, media);
        } else if (inside_style_rule && !looks_like_nested_rule(p)) {
            struct css_decl d;
            if (parse_one_decl(p, &d, &p->sheet->stats) && dcount < 128)
                decls[dcount++] = d;
        } else {
            parse_style_rule(p, parent_sels, layer, media);
        }
        if (p->pos == before && !p_eof(p)) p->pos++;
    }

    if (inside_style_rule && parent_sels && parent_sels->n > 0 && dcount > 0) {
        struct css_decl *stored = css_arena_alloc(p->arena, dcount * sizeof(*stored));
        if (!stored) return;
        memcpy(stored, decls, dcount * sizeof(*stored));
        uint32_t order = ++p->next_order;
        bool any_ok = false;
        for (size_t i = 0; i < parent_sels->n; i++) {
            struct css_rule r;
            memset(&r, 0, sizeof(r));
            if (parse_simple_selector_no_amp(p, parent_sels->s[i], parent_sels->l[i], &r.sel, 0)) {
                r.decls = stored;
                r.decl_count = dcount;
                r.layer = layer;
                r.media = media;
                r.order = order;
                sheet_push_rule(p->sheet, &r);
                any_ok = true;
            }
        }
        if (!any_ok) p->sheet->stats.rules_dropped++;
    }
}

struct css_sheet *css_sheet_parse(const char *css, size_t len, enum css_origin origin,
    const char *default_layer, struct css_stats *stats_out) {
    struct css_sheet *sh = calloc(1, sizeof(*sh));
    if (!sh) return NULL;
    css_arena_init(&sh->arena, CSS_MAX_ARENA_BYTES);
    sh->origin = origin;
    if (default_layer && *default_layer) {
        sh->default_layer = css_arena_strdup(&sh->arena, default_layer);
        if (sh->default_layer) sheet_note_layer(sh, sh->default_layer);
    }
    if (css && len == 0) len = strlen(css);
    if (len > CSS_MAX_SHEET_BYTES) len = CSS_MAX_SHEET_BYTES;

    if (css && len > 0) {
        struct css_parser p = { css, len, 0, sh, &sh->arena, 0, 0 };
        parse_block_contents(&p, NULL, sh->default_layer, NULL, false);
    }
    if (stats_out) *stats_out = sh->stats;
    return sh;
}

void css_sheet_destroy(struct css_sheet *sheet) {
    if (!sheet) return;
    free(sheet->rules);
    free(sheet->keyframes);
    css_arena_destroy(&sheet->arena);
    free(sheet);
}
