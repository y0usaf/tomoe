#include "internal.h"

static bool is_ws_c(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

static void trim_span(const char **s, size_t *len) {
    while (*len > 0 && is_ws_c((unsigned char)**s)) { (*s)++; (*len)--; }
    while (*len > 0 && is_ws_c((unsigned char)(*s)[*len - 1])) (*len)--;
}

static uint8_t clamp_u8(double v) {
    if (!(v > 0.0)) return 0;
    if (v >= 255.0) return 255;
    return (uint8_t)(v + 0.5);
}

static uint32_t pack_rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return ((uint32_t)r << 24) | ((uint32_t)g << 16) | ((uint32_t)b << 8) | (uint32_t)a;
}

static double clamp01(double v) { return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v); }

static size_t split_ws_tokens(const char *s, size_t len,
    const char **starts, size_t *lens, size_t cap) {
    size_t n = 0, i = 0;
    while (i < len && n < cap) {
        while (i < len && is_ws_c((unsigned char)s[i])) i++;
        if (i >= len) break;
        size_t st = i;
        int par = 0;
        while (i < len) {
            char c = s[i];
            if (c == '\'' || c == '"') {
                char q = c; i++;
                while (i < len && s[i] != q) { if (s[i] == '\\' && i + 1 < len) i++; i++; }
                if (i < len) i++;
                continue;
            }
            if (c == '(') par++;
            else if (c == ')' && par > 0) par--;
            else if (par == 0 && is_ws_c((unsigned char)c)) break;
            i++;
        }
        starts[n] = s + st;
        lens[n] = i - st;
        n++;
    }
    return n;
}

static size_t split_comma(const char *s, size_t len,
    const char **starts, size_t *lens, size_t cap) {
    size_t n = 0, seg = 0;
    int par = 0;
    for (size_t i = 0; i <= len; i++) {
        char c = (i < len) ? s[i] : ',';
        if (i < len && (c == '\'' || c == '"')) {
            char q = c; i++;
            while (i < len && s[i] != q) { if (s[i] == '\\' && i + 1 < len) i++; i++; }
            continue;
        }
        if (c == '(') par++;
        else if (c == ')' && par > 0) par--;
        else if (c == ',' && par == 0) {
            const char *a = s + seg;
            size_t al = i - seg;
            trim_span(&a, &al);
            if (al > 0 && n < cap) {
                starts[n] = a;
                lens[n] = al;
                n++;
            }
            seg = i + 1;
        }
    }
    return n;
}

static bool match_func(const char *s, size_t len, const char *fname,
    const char **inner_out, size_t *inner_len_out) {
    trim_span(&s, &len);
    size_t fl = strlen(fname);
    if (len < fl + 2) return false;
    if (!css_strcaseeq_n(s, fl, fname)) return false;
    if (s[fl] != '(' || s[len - 1] != ')') return false;
    *inner_out = s + fl + 1;
    *inner_len_out = len - fl - 2;
    return true;
}

static bool find_matching_paren(const char *s, size_t len, size_t open_pos, size_t *close_out) {
    int depth = 1;
    for (size_t i = open_pos + 1; i < len; i++) {
        char c = s[i];
        if (c == '\'' || c == '"') {
            char q = c; i++;
            while (i < len && s[i] != q) { if (s[i] == '\\' && i + 1 < len) i++; i++; }
            continue;
        }
        if (c == '(') depth++;
        else if (c == ')') {
            depth--;
            if (depth == 0) { *close_out = i; return true; }
        }
    }
    return false;
}

bool css_expand_vars(struct css_doc *doc, int32_t node_idx,
    const char *in, size_t in_len, char *out, size_t out_cap, size_t *out_len,
    const char **visited, int depth) {
    if (!in || !out || out_cap == 0) return false;
    if (depth > CSS_MAX_VAR_DEPTH) return false;
    size_t w = 0, i = 0;
    while (i < in_len) {

        bool is_var = (i + 4 <= in_len && css_strcaseeq_n(in + i, 4, "var(") &&
            (i == 0 || !isalnum((unsigned char)in[i - 1])));
        bool is_ld = (!is_var && i + 11 <= in_len && css_strcaseeq_n(in + i, 11, "light-dark(") &&
            (i == 0 || !isalnum((unsigned char)in[i - 1])));
        if (is_var) {
            size_t open = i + 3, close = 0;
            if (!find_matching_paren(in, in_len, open, &close)) return false;
            const char *arg = in + open + 1;
            size_t arg_len = close - open - 1;

            int par = 0;
            size_t comma = arg_len;
            for (size_t k = 0; k < arg_len; k++) {
                if (arg[k] == '(') par++;
                else if (arg[k] == ')' && par > 0) par--;
                else if (arg[k] == ',' && par == 0) { comma = k; break; }
            }
            const char *vname = arg;
            size_t vname_len = comma;
            trim_span(&vname, &vname_len);
            if (vname_len < 3 || vname[0] != '-' || vname[1] != '-') return false;

            for (int v = 0; v < depth; v++) {
                if (visited[v] && strlen(visited[v]) == vname_len &&
                    memcmp(visited[v], vname, vname_len) == 0)
                    return false;
            }
            char vname_z[128];
            if (vname_len >= sizeof(vname_z)) return false;
            memcpy(vname_z, vname, vname_len);
            vname_z[vname_len] = '\0';

            size_t found_len = 0;
            const char *found = css_lookup_cprop(doc, node_idx, vname, vname_len, &found_len);
            const char *chosen = NULL;
            size_t chosen_len = 0;
            if (found && found_len > 0) {
                chosen = found;
                chosen_len = found_len;
            } else if (comma < arg_len) {
                chosen = arg + comma + 1;
                chosen_len = arg_len - comma - 1;
                trim_span(&chosen, &chosen_len);
            } else {
                return false;
            }
            char sub[1024];
            size_t sub_len = 0;
            const char *next_vis[CSS_MAX_VAR_DEPTH + 2];
            for (int v = 0; v < depth; v++) next_vis[v] = visited[v];
            next_vis[depth] = vname_z;
            if (!css_expand_vars(doc, node_idx, chosen, chosen_len,
                    sub, sizeof(sub), &sub_len, next_vis, depth + 1))
                return false;
            if (w + sub_len >= out_cap) return false;
            if (sub_len) memcpy(out + w, sub, sub_len);
            w += sub_len;
            i = close + 1;
        } else if (is_ld) {
            size_t open = i + 10, close = 0;
            if (!find_matching_paren(in, in_len, open, &close)) return false;
            const char *arg = in + open + 1;
            size_t arg_len = close - open - 1;
            const char *parts[2]; size_t plens[2];
            if (split_comma(arg, arg_len, parts, plens, 2) < 2) return false;
            const char *pick = doc->media.dark ? parts[1] : parts[0];
            size_t pick_len = doc->media.dark ? plens[1] : plens[0];
            char sub[1024];
            size_t sub_len = 0;
            if (!css_expand_vars(doc, node_idx, pick, pick_len,
                    sub, sizeof(sub), &sub_len, visited, depth + 1))
                return false;
            if (w + sub_len >= out_cap) return false;
            if (sub_len) memcpy(out + w, sub, sub_len);
            w += sub_len;
            i = close + 1;
        } else {
            if (w + 1 >= out_cap) return false;
            out[w++] = in[i++];
        }
    }
    out[w] = '\0';
    if (out_len) *out_len = w;
    return true;
}

struct named_color { const char *name; uint32_t rgba; };
static const struct named_color named_colors[] = {
    { "transparent", 0x00000000u },
    { "black", 0x000000ffu }, { "white", 0xffffffffu },
    { "red", 0xff0000ffu }, { "green", 0x008000ffu }, { "blue", 0x0000ffffu },
    { "yellow", 0xffff00ffu }, { "cyan", 0x00ffffffu }, { "aqua", 0x00ffffffu },
    { "magenta", 0xff00ffffu }, { "fuchsia", 0xff00ffffu },
    { "gray", 0x808080ffu }, { "grey", 0x808080ffu }, { "silver", 0xc0c0c0ffu },
    { "maroon", 0x800000ffu }, { "olive", 0x808000ffu }, { "lime", 0x00ff00ffu },
    { "teal", 0x008080ffu }, { "navy", 0x000080ffu }, { "purple", 0x800080ffu },
    { "orange", 0xffa500ffu }, { "pink", 0xffc0cbffu }, { "brown", 0xa52a2affu },
    { "gold", 0xffd700ffu }, { "coral", 0xff7f50ffu }, { "crimson", 0xdc143cffu },
    { "indigo", 0x4b0082ffu }, { "violet", 0xee82eeffu }, { "plum", 0xdda0ddffu },
    { "salmon", 0xfa8072ffu }, { "tomato", 0xff6347ffu }, { "turquoise", 0x40e0d0ffu },
    { "chocolate", 0xd2691effu }, { "tan", 0xd2b48cffu }, { "khaki", 0xf0e68cffu },
    { "lavender", 0xe6e6faffu }, { "beige", 0xf5f5dcffu }, { "ivory", 0xfffff0ffu },
    { "linen", 0xfaf0e6ffu }, { "wheat", 0xf5deb3ffu }, { "snow", 0xfffafaffu },
    { "azure", 0xf0ffffffu }, { "mintcream", 0xf5fffaffu }, { "aliceblue", 0xf0f8ffffu },
    { "whitesmoke", 0xf5f5f5ffu }, { "gainsboro", 0xdcdcdcffu },
    { "lightgray", 0xd3d3d3ffu }, { "lightgrey", 0xd3d3d3ffu },
    { "darkgray", 0xa9a9a9ffu }, { "darkgrey", 0xa9a9a9ffu },
    { "dimgray", 0x696969ffu }, { "dimgrey", 0x696969ffu },
    { "slategray", 0x708090ffu }, { "slategrey", 0x708090ffu },
    { "darkslategray", 0x2f4f4fffu }, { "darkslategrey", 0x2f4f4fffu },
    { "lightslategray", 0x778899ffu }, { "lightslategrey", 0x778899ffu },
    { "steelblue", 0x4682b4ffu }, { "royalblue", 0x4169e1ffu },
    { "dodgerblue", 0x1e90ffffu }, { "deepskyblue", 0x00bfffffu },
    { "skyblue", 0x87ceebffu }, { "lightblue", 0xadd8e6ffu },
    { "darkblue", 0x00008bffu }, { "midnightblue", 0x191970ffu },
    { "cornflowerblue", 0x6495edffu }, { "cadetblue", 0x5f9ea0ffu },
    { "seagreen", 0x2e8b57ffu }, { "mediumseagreen", 0x3cb371ffu },
    { "forestgreen", 0x228b22ffu }, { "darkgreen", 0x006400ffu },
    { "lightgreen", 0x90ee90ffu }, { "springgreen", 0x00ff7fffu },
    { "limegreen", 0x32cd32ffu }, { "yellowgreen", 0x9acd32ffu },
    { "olivedrab", 0x6b8e23ffu }, { "darkolivegreen", 0x556b2fffu },
    { "darkcyan", 0x008b8bffu }, { "lightseagreen", 0x20b2aaffu },
    { "darkred", 0x8b0000ffu }, { "firebrick", 0xb22222ffu },
    { "indianred", 0xcd5c5cffu }, { "orangered", 0xff4500ffu },
    { "darkorange", 0xff8c00ffu }, { "hotpink", 0xff69b4ffu },
    { "deeppink", 0xff1493ffu }, { "lightpink", 0xffb6c1ffu },
    { "orchid", 0xda70d6ffu }, { "mediumpurple", 0x9370dbffu },
    { "rebeccapurple", 0x663399ffu }, { "blueviolet", 0x8a2be2ffu },
    { "darkviolet", 0x9400d3ffu }, { "slateblue", 0x6a5acdffu },
    { "goldenrod", 0xdaa520ffu }, { "darkgoldenrod", 0xb8860bffu },
    { "peru", 0xcd853fffu }, { "sienna", 0xa0522dffu }, { "saddlebrown", 0x8b4513ffu },
    { "sandybrown", 0xf4a460ffu }, { "rosybrown", 0xbc8f8fffu }
};

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static double srgb_to_lin(double c) {
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}
static double lin_to_srgb(double c) {
    c = clamp01(c);
    return c <= 0.0031308 ? 12.92 * c : 1.055 * pow(c, 1.0 / 2.4) - 0.055;
}

static void rgba_to_oklab(uint32_t c, double *L, double *a, double *b, double *alpha) {
    double r = srgb_to_lin(((c >> 24) & 0xff) / 255.0);
    double g = srgb_to_lin(((c >> 16) & 0xff) / 255.0);
    double bl = srgb_to_lin(((c >> 8) & 0xff) / 255.0);
    *alpha = (c & 0xff) / 255.0;
    double l = cbrt(0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * bl);
    double m = cbrt(0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * bl);
    double s = cbrt(0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * bl);
    *L = 0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s;
    *a = 1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s;
    *b = 0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s;
}

static uint32_t oklab_to_rgba(double L, double a, double b, double alpha) {
    double l_ = L + 0.3963377774 * a + 0.2158037573 * b;
    double m_ = L - 0.1055613458 * a - 0.0638541728 * b;
    double s_ = L - 0.0894841775 * a - 1.2914855480 * b;
    double l = l_ * l_ * l_;
    double m = m_ * m_ * m_;
    double s = s_ * s_ * s_;
    double r = +4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s;
    double g = -1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s;
    double bl = -0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s;
    return pack_rgba(
        clamp_u8(lin_to_srgb(r) * 255.0),
        clamp_u8(lin_to_srgb(g) * 255.0),
        clamp_u8(lin_to_srgb(bl) * 255.0),
        clamp_u8(clamp01(alpha) * 255.0));
}

static bool parse_angle_deg(const char *s, size_t len, double *deg_out) {
    trim_span(&s, &len);
    if (len == 0) return false;
    char buf[64];
    if (len >= sizeof(buf)) return false;
    memcpy(buf, s, len);
    buf[len] = '\0';
    char *end = NULL;
    double v = strtod(buf, &end);
    if (end == buf || !isfinite(v)) return false;
    size_t ulen = len - (size_t)(end - buf);
    if (ulen == 0 || css_strcaseeq_n(end, ulen, "deg")) { *deg_out = v; return true; }
    if (css_strcaseeq_n(end, ulen, "rad")) { *deg_out = v * (180.0 / M_PI); return true; }
    if (css_strcaseeq_n(end, ulen, "grad")) { *deg_out = v * 0.9; return true; }
    if (css_strcaseeq_n(end, ulen, "turn")) { *deg_out = v * 360.0; return true; }
    return false;
}

static bool parse_number_or_pct(const char *s, size_t len, double pct_scale, double *out) {
    trim_span(&s, &len);
    if (len == 0) return false;
    char buf[64];
    if (len >= sizeof(buf)) return false;
    memcpy(buf, s, len);
    buf[len] = '\0';
    char *end = NULL;
    double v = strtod(buf, &end);
    if (end == buf || !isfinite(v)) return false;
    if (*end == '%' && end[1] == '\0') { *out = (v / 100.0) * pct_scale; return true; }
    if (*end == '\0') { *out = v; return true; }
    return false;
}

static size_t split_color_args(const char *s, size_t len,
    const char **args, size_t *alens, size_t cap,
    const char **alpha_s, size_t *alpha_l) {
    *alpha_s = NULL; *alpha_l = 0;

    int par = 0;
    size_t main_len = len;
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '(') par++;
        else if (s[i] == ')' && par > 0) par--;
        else if (s[i] == '/' && par == 0) {
            main_len = i;
            const char *as = s + i + 1;
            size_t al = len - i - 1;
            trim_span(&as, &al);
            *alpha_s = as; *alpha_l = al;
            break;
        }
    }

    bool has_comma = false;
    par = 0;
    for (size_t i = 0; i < main_len; i++) {
        if (s[i] == '(') par++;
        else if (s[i] == ')' && par > 0) par--;
        else if (s[i] == ',' && par == 0) { has_comma = true; break; }
    }
    if (has_comma) return split_comma(s, main_len, args, alens, cap);
    return split_ws_tokens(s, main_len, args, alens, cap);
}

static bool parse_color_depth(const char *s, size_t len, const struct css_val_ctx *ctx,
    uint32_t *rgba_out, bool *is_currentcolor, int depth) {
    if (depth > 8) return false;
    if (is_currentcolor) *is_currentcolor = false;
    trim_span(&s, &len);
    if (len == 0) return false;

    if (css_strcaseeq_n(s, len, "currentcolor")) {
        if (is_currentcolor) *is_currentcolor = true;
        *rgba_out = ctx ? ctx->current_color : 0xffffffffu;
        return true;
    }

    if (s[0] == '#') {
        if (len == 4 || len == 5) {
            int r = hex_val(s[1]), g = hex_val(s[2]), b = hex_val(s[3]);
            int a = (len == 5) ? hex_val(s[4]) : 15;
            if (r < 0 || g < 0 || b < 0 || a < 0) return false;
            *rgba_out = pack_rgba((uint8_t)(r * 17), (uint8_t)(g * 17),
                                  (uint8_t)(b * 17), (uint8_t)(a * 17));
            return true;
        }
        if (len == 7 || len == 9) {
            int d[8];
            for (size_t i = 0; i < len - 1; i++) {
                d[i] = hex_val(s[1 + i]);
                if (d[i] < 0) return false;
            }
            uint8_t r = (uint8_t)(d[0] * 16 + d[1]);
            uint8_t g = (uint8_t)(d[2] * 16 + d[3]);
            uint8_t b = (uint8_t)(d[4] * 16 + d[5]);
            uint8_t a = (len == 9) ? (uint8_t)(d[6] * 16 + d[7]) : 255;
            *rgba_out = pack_rgba(r, g, b, a);
            return true;
        }
        return false;
    }

    const char *inner = NULL;
    size_t ilen = 0;

    if (match_func(s, len, "rgb", &inner, &ilen) || match_func(s, len, "rgba", &inner, &ilen)) {
        const char *args[6]; size_t alens[6];
        const char *as = NULL; size_t al = 0;
        size_t n = split_color_args(inner, ilen, args, alens, 6, &as, &al);

        if (n >= 5 && css_strcaseeq_n(args[0], alens[0], "from")) {
            uint32_t base = 0;
            if (!parse_color_depth(args[1], alens[1], ctx, &base, NULL, depth + 1)) return false;
            double a = (base & 0xff) / 255.0;
            if (as && al > 0 && !parse_number_or_pct(as, al, 1.0, &a)) return false;
            *rgba_out = (base & 0xffffff00u) | clamp_u8(clamp01(a) * 255.0);
            return true;
        }
        if (n < 3) return false;
        double r = 0, g = 0, b = 0, a = 1.0;
        if (!parse_number_or_pct(args[0], alens[0], 255.0, &r) ||
            !parse_number_or_pct(args[1], alens[1], 255.0, &g) ||
            !parse_number_or_pct(args[2], alens[2], 255.0, &b)) return false;
        if (as && al > 0) {
            if (!parse_number_or_pct(as, al, 1.0, &a)) return false;
        } else if (n >= 4) {
            if (!parse_number_or_pct(args[3], alens[3], 1.0, &a)) return false;
        }
        *rgba_out = pack_rgba(clamp_u8(r), clamp_u8(g), clamp_u8(b), clamp_u8(clamp01(a) * 255.0));
        return true;
    }

    if (match_func(s, len, "hsl", &inner, &ilen) || match_func(s, len, "hsla", &inner, &ilen)) {
        const char *args[5]; size_t alens[5];
        const char *as = NULL; size_t al = 0;
        size_t n = split_color_args(inner, ilen, args, alens, 5, &as, &al);
        if (n < 3) return false;
        double h = 0, sat = 0, lit = 0, a = 1.0;
        if (!parse_angle_deg(args[0], alens[0], &h)) return false;
        if (!parse_number_or_pct(args[1], alens[1], 100.0, &sat)) return false;
        if (!parse_number_or_pct(args[2], alens[2], 100.0, &lit)) return false;
        if (as && al > 0) { if (!parse_number_or_pct(as, al, 1.0, &a)) return false; }
        else if (n >= 4) { if (!parse_number_or_pct(args[3], alens[3], 1.0, &a)) return false; }
        h = fmod(h, 360.0); if (h < 0.0) h += 360.0;
        sat = clamp01(sat / 100.0);
        lit = clamp01(lit / 100.0);
        double c = (1.0 - fabs(2.0 * lit - 1.0)) * sat;
        double x = c * (1.0 - fabs(fmod(h / 60.0, 2.0) - 1.0));
        double m = lit - c / 2.0;
        double r1 = 0, g1 = 0, b1 = 0;
        if (h < 60.0) { r1 = c; g1 = x; }
        else if (h < 120.0) { r1 = x; g1 = c; }
        else if (h < 180.0) { g1 = c; b1 = x; }
        else if (h < 240.0) { g1 = x; b1 = c; }
        else if (h < 300.0) { r1 = x; b1 = c; }
        else { r1 = c; b1 = x; }
        *rgba_out = pack_rgba(clamp_u8((r1 + m) * 255.0), clamp_u8((g1 + m) * 255.0),
                              clamp_u8((b1 + m) * 255.0), clamp_u8(clamp01(a) * 255.0));
        return true;
    }

    if (match_func(s, len, "oklch", &inner, &ilen)) {
        const char *args[5]; size_t alens[5];
        const char *as = NULL; size_t al = 0;
        size_t n = split_color_args(inner, ilen, args, alens, 5, &as, &al);
        if (n < 3) return false;
        double L = 0, C = 0, H = 0, a = 1.0;
        if (!parse_number_or_pct(args[0], alens[0], 1.0, &L)) return false;
        if (!parse_number_or_pct(args[1], alens[1], 0.4, &C)) return false;
        if (css_strcaseeq_n(args[2], alens[2], "none")) H = 0.0;
        else if (!parse_angle_deg(args[2], alens[2], &H)) return false;
        if (as && al > 0) { if (!parse_number_or_pct(as, al, 1.0, &a)) return false; }
        double hrad = H * (M_PI / 180.0);
        *rgba_out = oklab_to_rgba(clamp01(L), C * cos(hrad), C * sin(hrad), a);
        return true;
    }

    if (match_func(s, len, "color-mix", &inner, &ilen)) {
        const char *segs[4]; size_t slens[4];
        if (split_comma(inner, ilen, segs, slens, 4) != 3) return false;
        const char *mtoks[4]; size_t mlens[4];
        size_t mn = split_ws_tokens(segs[0], slens[0], mtoks, mlens, 4);
        if (mn < 2 || !css_strcaseeq_n(mtoks[0], mlens[0], "in")) return false;
        bool use_oklab = css_strcaseeq_n(mtoks[1], mlens[1], "oklab");
        bool use_srgb = css_strcaseeq_n(mtoks[1], mlens[1], "srgb");
        if (!use_oklab && !use_srgb) return false;

        uint32_t cols[2] = { 0, 0 };
        double pcts[2] = { -1.0, -1.0 };
        for (int k = 0; k < 2; k++) {
            const char *t[3]; size_t tl[3];
            size_t tn = split_ws_tokens(segs[1 + k], slens[1 + k], t, tl, 3);
            if (tn == 0 || tn > 2) return false;
            if (tn == 1) {
                if (!parse_color_depth(t[0], tl[0], ctx, &cols[k], NULL, depth + 1)) return false;
            } else {

                if (t[1][tl[1] - 1] == '%') {
                    if (!parse_color_depth(t[0], tl[0], ctx, &cols[k], NULL, depth + 1)) return false;
                    if (!parse_number_or_pct(t[1], tl[1], 100.0, &pcts[k])) return false;
                } else {
                    if (!parse_number_or_pct(t[0], tl[0], 100.0, &pcts[k])) return false;
                    if (!parse_color_depth(t[1], tl[1], ctx, &cols[k], NULL, depth + 1)) return false;
                }
            }
        }
        if (pcts[0] < 0 && pcts[1] < 0) { pcts[0] = 50.0; pcts[1] = 50.0; }
        else if (pcts[0] < 0) pcts[0] = 100.0 - pcts[1];
        else if (pcts[1] < 0) pcts[1] = 100.0 - pcts[0];
        if (pcts[0] < 0 || pcts[1] < 0 || pcts[0] + pcts[1] <= 0.0) return false;
        double sum = pcts[0] + pcts[1];
        double alpha_mult = sum < 100.0 ? sum / 100.0 : 1.0;
        double w1 = pcts[0] / sum, w2 = pcts[1] / sum;
        if (use_srgb) {
            double a1 = (cols[0] & 0xff) / 255.0, a2 = (cols[1] & 0xff) / 255.0;
            double a_out = w1 * a1 + w2 * a2;
            double r = 0, g = 0, b = 0;
            if (a_out > 1e-6) {
                r = (w1 * ((cols[0] >> 24) & 0xff) * a1 + w2 * ((cols[1] >> 24) & 0xff) * a2) / a_out;
                g = (w1 * ((cols[0] >> 16) & 0xff) * a1 + w2 * ((cols[1] >> 16) & 0xff) * a2) / a_out;
                b = (w1 * ((cols[0] >> 8) & 0xff) * a1 + w2 * ((cols[1] >> 8) & 0xff) * a2) / a_out;
            }
            *rgba_out = pack_rgba(clamp_u8(r), clamp_u8(g), clamp_u8(b),
                                  clamp_u8(clamp01(a_out * alpha_mult) * 255.0));
        } else {
            double L1, a1, b1, al1, L2, a2, b2, al2;
            rgba_to_oklab(cols[0], &L1, &a1, &b1, &al1);
            rgba_to_oklab(cols[1], &L2, &a2, &b2, &al2);
            double a_out = w1 * al1 + w2 * al2;
            double L = 0, oa = 0, ob = 0;
            if (a_out > 1e-6) {
                L = (w1 * L1 * al1 + w2 * L2 * al2) / a_out;
                oa = (w1 * a1 * al1 + w2 * a2 * al2) / a_out;
                ob = (w1 * b1 * al1 + w2 * b2 * al2) / a_out;
            }
            *rgba_out = oklab_to_rgba(L, oa, ob, a_out * alpha_mult);
        }
        return true;
    }

    for (size_t i = 0; i < sizeof(named_colors) / sizeof(named_colors[0]); i++) {
        if (css_strcaseeq_n(s, len, named_colors[i].name)) {
            *rgba_out = named_colors[i].rgba;
            return true;
        }
    }
    return false;
}

bool css_parse_color(const char *s, size_t len, const struct css_val_ctx *ctx,
    uint32_t *rgba_out, bool *is_currentcolor) {
    return parse_color_depth(s, len, ctx, rgba_out, is_currentcolor, 0);
}

uint32_t css_lerp_color_premul(uint32_t c0, uint32_t c1, double t) {
    t = clamp01(t);
    double a0 = (c0 & 0xff) / 255.0, a1 = (c1 & 0xff) / 255.0;
    double a = a0 + (a1 - a0) * t;
    if (a < 1e-6) return 0;
    double r0 = ((c0 >> 24) & 0xff) * a0, r1 = ((c1 >> 24) & 0xff) * a1;
    double g0 = ((c0 >> 16) & 0xff) * a0, g1 = ((c1 >> 16) & 0xff) * a1;
    double b0 = ((c0 >> 8) & 0xff) * a0, b1 = ((c1 >> 8) & 0xff) * a1;
    double r = (r0 + (r1 - r0) * t) / a;
    double g = (g0 + (g1 - g0) * t) / a;
    double b = (b0 + (b1 - b0) * t) / a;
    return pack_rgba(clamp_u8(r), clamp_u8(g), clamp_u8(b), clamp_u8(a * 255.0));
}

struct calc_val {
    double px;
    double pct;
    bool is_number;
    bool is_time;
};

struct calc_state {
    const char *s;
    size_t len;
    size_t pos;
    const struct css_val_ctx *ctx;
    int depth;
};

static void calc_ws(struct calc_state *cs) {
    while (cs->pos < cs->len && is_ws_c((unsigned char)cs->s[cs->pos])) cs->pos++;
}

static bool calc_parse_expr(struct calc_state *cs, struct calc_val *out);

static bool calc_parse_primary(struct calc_state *cs, struct calc_val *out) {
    if (cs->depth > CSS_MAX_CALC_DEPTH) return false;
    calc_ws(cs);
    if (cs->pos >= cs->len) return false;
    char c = cs->s[cs->pos];
    if (c == '(') {
        cs->pos++;
        cs->depth++;
        bool ok = calc_parse_expr(cs, out);
        cs->depth--;
        calc_ws(cs);
        if (!ok || cs->pos >= cs->len || cs->s[cs->pos] != ')') return false;
        cs->pos++;
        return true;
    }
    if (c == '+' || c == '-') {

        bool neg = (c == '-');
        if (cs->pos + 1 < cs->len &&
            (cs->s[cs->pos + 1] == '(' || isalpha((unsigned char)cs->s[cs->pos + 1]))) {
            cs->pos++;
            cs->depth++;
            bool ok = calc_parse_primary(cs, out);
            cs->depth--;
            if (ok && neg) { out->px = -out->px; out->pct = -out->pct; }
            return ok;
        }
    }

    if (isalpha((unsigned char)c)) {
        size_t id_st = cs->pos;
        while (cs->pos < cs->len && (isalnum((unsigned char)cs->s[cs->pos]) || cs->s[cs->pos] == '-'))
            cs->pos++;
        const char *fn = cs->s + id_st;
        size_t fnl = cs->pos - id_st;
        if (cs->pos >= cs->len || cs->s[cs->pos] != '(') return false;
        cs->pos++;
        bool is_calc = css_strcaseeq_n(fn, fnl, "calc");
        bool is_min = css_strcaseeq_n(fn, fnl, "min");
        bool is_max = css_strcaseeq_n(fn, fnl, "max");
        bool is_clamp = css_strcaseeq_n(fn, fnl, "clamp");
        if (!is_calc && !is_min && !is_max && !is_clamp) return false;

        cs->depth++;
        struct calc_val args[8];
        int argc = 0;
        while (argc < 8) {
            if (!calc_parse_expr(cs, &args[argc])) { cs->depth--; return false; }
            argc++;
            calc_ws(cs);
            if (cs->pos < cs->len && cs->s[cs->pos] == ',') { cs->pos++; continue; }
            break;
        }
        cs->depth--;
        calc_ws(cs);
        if (cs->pos >= cs->len || cs->s[cs->pos] != ')') return false;
        cs->pos++;

        double ref = (cs->ctx && cs->ctx->doc) ? cs->ctx->doc->media.width : 0.0;
        if (is_calc) {
            if (argc != 1) return false;
            *out = args[0];
            return true;
        }
        if (is_min || is_max) {
            if (argc < 1) return false;
            struct calc_val best = args[0];
            double best_v = best.px + ref * (best.pct / 100.0);
            for (int k = 1; k < argc; k++) {
                double v = args[k].px + ref * (args[k].pct / 100.0);
                if ((is_min && v < best_v) || (is_max && v > best_v)) {
                    best = args[k]; best_v = v;
                }
            }
            *out = best;
            return true;
        }

        if (argc != 3) return false;
        double v0 = args[0].px + ref * (args[0].pct / 100.0);
        double v1 = args[1].px + ref * (args[1].pct / 100.0);
        double v2 = args[2].px + ref * (args[2].pct / 100.0);
        if (v1 < v0) *out = args[0];
        else if (v1 > v2) *out = args[2];
        else *out = args[1];
        return true;
    }

    char buf[64];
    size_t st = cs->pos;
    size_t n = 0;
    if (cs->s[cs->pos] == '+' || cs->s[cs->pos] == '-') {
        if (n + 1 < sizeof(buf)) buf[n++] = cs->s[cs->pos];
        cs->pos++;
    }
    bool saw_digit = false, saw_dot = false;
    while (cs->pos < cs->len) {
        char ch = cs->s[cs->pos];
        if (isdigit((unsigned char)ch)) { saw_digit = true; if (n + 1 < sizeof(buf)) buf[n++] = ch; cs->pos++; }
        else if (ch == '.' && !saw_dot) { saw_dot = true; if (n + 1 < sizeof(buf)) buf[n++] = ch; cs->pos++; }
        else break;
    }
    if (!saw_digit) { cs->pos = st; return false; }
    if (cs->pos < cs->len && (cs->s[cs->pos] == 'e' || cs->s[cs->pos] == 'E')) {
        size_t es = cs->pos;
        if (n + 1 < sizeof(buf)) buf[n++] = cs->s[cs->pos++];
        if (cs->pos < cs->len && (cs->s[cs->pos] == '+' || cs->s[cs->pos] == '-')) {
            if (n + 1 < sizeof(buf)) buf[n++] = cs->s[cs->pos++];
        }
        bool ed = false;
        while (cs->pos < cs->len && isdigit((unsigned char)cs->s[cs->pos])) {
            ed = true;
            if (n + 1 < sizeof(buf)) buf[n++] = cs->s[cs->pos++];
        }
        if (!ed) { cs->pos = es; n = es - st; }
    }
    buf[n] = '\0';
    double num = strtod(buf, NULL);
    if (!isfinite(num)) return false;

    size_t ust = cs->pos;
    if (cs->pos < cs->len && cs->s[cs->pos] == '%') {
        cs->pos++;
        *out = (struct calc_val){ 0.0, num, false, false };
        return true;
    }
    while (cs->pos < cs->len && isalpha((unsigned char)cs->s[cs->pos])) cs->pos++;
    const char *u = cs->s + ust;
    size_t ul = cs->pos - ust;
    if (ul == 0) {
        *out = (struct calc_val){ num, 0.0, true, false };
        return true;
    }
    double em = cs->ctx ? cs->ctx->font_size : 14.0;
    double rem = cs->ctx ? cs->ctx->root_font_size : 14.0;
    double vw = (cs->ctx && cs->ctx->doc) ? cs->ctx->doc->media.width : 1920.0;
    double vh = (cs->ctx && cs->ctx->doc) ? cs->ctx->doc->media.height : 1080.0;
    if (css_strcaseeq_n(u, ul, "px")) { *out = (struct calc_val){ num, 0.0, false, false }; return true; }
    if (css_strcaseeq_n(u, ul, "em")) { *out = (struct calc_val){ num * em, 0.0, false, false }; return true; }
    if (css_strcaseeq_n(u, ul, "rem")) { *out = (struct calc_val){ num * rem, 0.0, false, false }; return true; }
    if (css_strcaseeq_n(u, ul, "vw")) { *out = (struct calc_val){ num * vw * 0.01, 0.0, false, false }; return true; }
    if (css_strcaseeq_n(u, ul, "vh")) { *out = (struct calc_val){ num * vh * 0.01, 0.0, false, false }; return true; }
    if (css_strcaseeq_n(u, ul, "vmin")) { *out = (struct calc_val){ num * fmin(vw, vh) * 0.01, 0.0, false, false }; return true; }
    if (css_strcaseeq_n(u, ul, "vmax")) { *out = (struct calc_val){ num * fmax(vw, vh) * 0.01, 0.0, false, false }; return true; }
    if (css_strcaseeq_n(u, ul, "pt")) { *out = (struct calc_val){ num * (4.0 / 3.0), 0.0, false, false }; return true; }
    if (css_strcaseeq_n(u, ul, "ms")) { *out = (struct calc_val){ num * 0.001, 0.0, false, true }; return true; }
    if (css_strcaseeq_n(u, ul, "s")) { *out = (struct calc_val){ num, 0.0, false, true }; return true; }
    return false;
}

static bool calc_parse_term(struct calc_state *cs, struct calc_val *out) {
    if (!calc_parse_primary(cs, out)) return false;
    for (;;) {
        calc_ws(cs);
        if (cs->pos >= cs->len) break;
        char op = cs->s[cs->pos];
        if (op != '*' && op != '/') break;
        cs->pos++;
        struct calc_val rhs;
        if (!calc_parse_primary(cs, &rhs)) return false;
        if (op == '*') {
            if (rhs.is_number) {
                out->px *= rhs.px;
                out->pct *= rhs.px;
            } else if (out->is_number) {
                double k = out->px;
                *out = rhs;
                out->px *= k;
                out->pct *= k;
            } else {
                return false;
            }
        } else {
            if (!rhs.is_number || fabs(rhs.px) < 1e-12) return false;
            out->px /= rhs.px;
            out->pct /= rhs.px;
        }
    }
    return true;
}

static bool calc_parse_expr(struct calc_state *cs, struct calc_val *out) {
    if (!calc_parse_term(cs, out)) return false;
    for (;;) {
        calc_ws(cs);
        if (cs->pos >= cs->len) break;
        char op = cs->s[cs->pos];
        if (op != '+' && op != '-') break;
        cs->pos++;
        struct calc_val rhs;
        if (!calc_parse_term(cs, &rhs)) return false;
        if (op == '+') {
            out->px += rhs.px;
            out->pct += rhs.pct;
        } else {
            out->px -= rhs.px;
            out->pct -= rhs.pct;
        }
        out->is_number = out->is_number && rhs.is_number;
        out->is_time = out->is_time || rhs.is_time;
    }
    return true;
}

bool css_parse_len(const char *s, size_t len, const struct css_val_ctx *ctx,
    bool allow_auto, bool allow_none, struct css_len *out) {
    trim_span(&s, &len);
    if (len == 0) return false;
    if (allow_auto && css_strcaseeq_n(s, len, "auto")) {
        *out = (struct css_len){ 0, 0, CSS_LEN_AUTO };
        return true;
    }
    if (allow_none && css_strcaseeq_n(s, len, "none")) {
        *out = (struct css_len){ 0, 0, CSS_LEN_NONE };
        return true;
    }
    struct calc_state cs = { s, len, 0, ctx, 0 };
    struct calc_val v;
    if (!calc_parse_primary(&cs, &v)) return false;
    calc_ws(&cs);
    if (cs.pos != cs.len) return false;

    if (v.is_time || (v.is_number && fabs(v.px) > 1e-9)) return false;
    if (!isfinite(v.px) || !isfinite(v.pct)) return false;
    *out = (struct css_len){ (float)v.px, (float)v.pct, CSS_LEN_PX };
    return true;
}

double css_resolve_len(struct css_len l, double ref) {
    if (l.kind != CSS_LEN_PX) return 0.0;
    if (l.pct == 0.0f || !isfinite(ref)) return (double)l.px;
    return (double)l.px + ref * ((double)l.pct * 0.01);
}

static bool parse_time_sec(const char *s, size_t len, float *sec_out) {
    trim_span(&s, &len);
    if (len == 0) return false;
    if (memchr(s, '(', len) != NULL) {
        struct calc_state cs = { s, len, 0, NULL, 0 };
        struct calc_val v;
        if (!calc_parse_primary(&cs, &v)) return false;
        calc_ws(&cs);
        if (cs.pos != cs.len || !isfinite(v.px)) return false;
        if (!v.is_time && !(v.is_number && fabs(v.px) < 1e-12)) return false;
        *sec_out = (float)v.px;
        return true;
    }
    char buf[64];
    if (len >= sizeof(buf)) return false;
    memcpy(buf, s, len); buf[len] = '\0';
    char *end = NULL;
    double v = strtod(buf, &end);
    if (end == buf || !isfinite(v)) return false;
    size_t ul = len - (size_t)(end - buf);
    if (css_strcaseeq_n(end, ul, "ms")) { *sec_out = (float)(v * 0.001); return true; }
    if (css_strcaseeq_n(end, ul, "s")) { *sec_out = (float)v; return true; }
    if (ul == 0 && v == 0.0) { *sec_out = 0.0f; return true; }
    return false;
}

static bool parse_timing(const char *s, size_t len, struct css_timing *out) {
    trim_span(&s, &len);
    memset(out, 0, sizeof(*out));
    if (css_strcaseeq_n(s, len, "ease")) { out->kind = CSS_TIMING_EASE; return true; }
    if (css_strcaseeq_n(s, len, "linear")) { out->kind = CSS_TIMING_LINEAR; return true; }
    if (css_strcaseeq_n(s, len, "ease-in")) { out->kind = CSS_TIMING_EASE_IN; return true; }
    if (css_strcaseeq_n(s, len, "ease-out")) { out->kind = CSS_TIMING_EASE_OUT; return true; }
    if (css_strcaseeq_n(s, len, "ease-in-out")) { out->kind = CSS_TIMING_EASE_IN_OUT; return true; }
    const char *in = NULL; size_t il = 0;
    if (match_func(s, len, "cubic-bezier", &in, &il)) {
        const char *a[4]; size_t al[4];
        if (split_comma(in, il, a, al, 4) != 4) return false;
        double v[4];
        for (int i = 0; i < 4; i++) {
            if (!parse_number_or_pct(a[i], al[i], 1.0, &v[i])) return false;
        }
        out->kind = CSS_TIMING_CUBIC_BEZIER;
        out->x1 = (float)clamp01(v[0]); out->y1 = (float)v[1];
        out->x2 = (float)clamp01(v[2]); out->y2 = (float)v[3];
        return true;
    }
    if (match_func(s, len, "steps", &in, &il)) {
        const char *a[2]; size_t al[2];
        size_t n = split_comma(in, il, a, al, 2);
        if (n < 1) return false;
        double cnt = 0;
        if (!parse_number_or_pct(a[0], al[0], 1.0, &cnt) || cnt < 1.0) return false;
        out->kind = CSS_TIMING_STEPS;
        out->steps = (int)cnt;
        out->step_start = (n >= 2 && (css_strcaseeq_n(a[1], al[1], "start") ||
                                      css_strcaseeq_n(a[1], al[1], "jump-start")));
        return true;
    }
    return false;
}

static double eval_cubic_bezier(double x1, double y1, double x2, double y2, double x) {
    if (x <= 0.0) return 0.0;
    if (x >= 1.0) return 1.0;

    double cx = 3.0 * x1, bx = 3.0 * (x2 - x1) - cx, ax = 1.0 - cx - bx;
    double cy = 3.0 * y1, by = 3.0 * (y2 - y1) - cy, ay = 1.0 - cy - by;
    double t = x;
    for (int i = 0; i < 6; i++) {
        double xt = ((ax * t + bx) * t + cx) * t - x;
        double dxt = (3.0 * ax * t + 2.0 * bx) * t + cx;
        if (fabs(xt) < 1e-6) break;
        if (fabs(dxt) < 1e-6) break;
        t -= xt / dxt;
        if (t < 0.0) t = 0.0; else if (t > 1.0) t = 1.0;
    }
    return ((ay * t + by) * t + cy) * t;
}

double css_eval_timing(const struct css_timing *tm, double t) {
    t = clamp01(t);
    switch (tm->kind) {
    case CSS_TIMING_LINEAR:      return t;
    case CSS_TIMING_EASE:        return eval_cubic_bezier(0.25, 0.1, 0.25, 1.0, t);
    case CSS_TIMING_EASE_IN:     return eval_cubic_bezier(0.42, 0.0, 1.0, 1.0, t);
    case CSS_TIMING_EASE_OUT:    return eval_cubic_bezier(0.0, 0.0, 0.58, 1.0, t);
    case CSS_TIMING_EASE_IN_OUT: return eval_cubic_bezier(0.42, 0.0, 0.58, 1.0, t);
    case CSS_TIMING_CUBIC_BEZIER:
        return eval_cubic_bezier(tm->x1, tm->y1, tm->x2, tm->y2, t);
    case CSS_TIMING_STEPS: {
        int s = tm->steps > 0 ? tm->steps : 1;
        double idx = floor(t * s) + (tm->step_start ? 1.0 : 0.0);
        if (t >= 1.0) return 1.0;
        return clamp01(idx / (double)s);
    }
    }
    return t;
}

static bool parse_gradient(const char *s, size_t len, const struct css_val_ctx *ctx,
    struct css_style *st) {
    const char *in = NULL; size_t il = 0;
    bool is_lin = match_func(s, len, "linear-gradient", &in, &il);
    bool is_rad = !is_lin && match_func(s, len, "radial-gradient", &in, &il);
    if (!is_lin && !is_rad) return false;

    const char *segs[10]; size_t slens[10];
    size_t n = split_comma(in, il, segs, slens, 10);
    if (n < 2) return false;

    size_t stop_start = 0;
    float geom[4] = { 0 };
    if (is_lin) {
        double deg = 180.0;
        double parsed_deg = 0;
        if (parse_angle_deg(segs[0], slens[0], &parsed_deg)) {
            deg = parsed_deg;
            stop_start = 1;
        } else if (slens[0] > 3 && css_strcaseeq_n(segs[0], 3, "to ")) {
            const char *t[4]; size_t tl[4];
            size_t tn = split_ws_tokens(segs[0] + 3, slens[0] - 3, t, tl, 4);
            bool top = false, bottom = false, left = false, right = false;
            for (size_t i = 0; i < tn; i++) {
                if (css_strcaseeq_n(t[i], tl[i], "top")) top = true;
                else if (css_strcaseeq_n(t[i], tl[i], "bottom")) bottom = true;
                else if (css_strcaseeq_n(t[i], tl[i], "left")) left = true;
                else if (css_strcaseeq_n(t[i], tl[i], "right")) right = true;
            }
            if (top && right) deg = 45.0;
            else if (bottom && right) deg = 135.0;
            else if (bottom && left) deg = 225.0;
            else if (top && left) deg = 315.0;
            else if (top) deg = 0.0;
            else if (right) deg = 90.0;
            else if (bottom) deg = 180.0;
            else if (left) deg = 270.0;
            stop_start = 1;
        }
        geom[0] = (float)(deg * (M_PI / 180.0));
    } else {

        geom[0] = 0.5f; geom[1] = 0.5f; geom[2] = 0.5f; geom[3] = 0.5f;
        uint32_t probe = 0;
        const char *t[6]; size_t tl[6];
        size_t tn = split_ws_tokens(segs[0], slens[0], t, tl, 6);
        if (tn > 0 && !parse_color_depth(t[0], tl[0], ctx, &probe, NULL, 0)) {
            stop_start = 1;
            for (size_t i = 0; i < tn; i++) {
                if (css_strcaseeq_n(t[i], tl[i], "at") && i + 1 < tn) {
                    double px = 50.0, py = 50.0;
                    if (css_strcaseeq_n(t[i + 1], tl[i + 1], "left")) px = 0.0;
                    else if (css_strcaseeq_n(t[i + 1], tl[i + 1], "right")) px = 100.0;
                    else if (css_strcaseeq_n(t[i + 1], tl[i + 1], "center")) px = 50.0;
                    else parse_number_or_pct(t[i + 1], tl[i + 1], 100.0, &px);
                    if (i + 2 < tn) {
                        if (css_strcaseeq_n(t[i + 2], tl[i + 2], "top")) py = 0.0;
                        else if (css_strcaseeq_n(t[i + 2], tl[i + 2], "bottom")) py = 100.0;
                        else if (css_strcaseeq_n(t[i + 2], tl[i + 2], "center")) py = 50.0;
                        else parse_number_or_pct(t[i + 2], tl[i + 2], 100.0, &py);
                    }
                    geom[0] = (float)(px * 0.01);
                    geom[1] = (float)(py * 0.01);
                    break;
                }
            }
        }
    }

    uint32_t stop_rgba[CSS_PAINT_STOPS];
    float stop_at[CSS_PAINT_STOPS];
    bool has_pos[CSS_PAINT_STOPS];
    int sc = 0;
    for (size_t i = stop_start; i < n && sc < CSS_PAINT_STOPS; i++) {
        const char *t[3]; size_t tl[3];
        size_t tn = split_ws_tokens(segs[i], slens[i], t, tl, 3);
        if (tn == 0) continue;
        uint32_t col = 0;
        if (!parse_color_depth(t[0], tl[0], ctx, &col, NULL, 0)) return false;
        stop_rgba[sc] = col;
        has_pos[sc] = false;
        stop_at[sc] = 0.0f;
        if (tn >= 2) {
            double pos = 0.0;
            if (parse_number_or_pct(t[1], tl[1], 100.0, &pos)) {
                stop_at[sc] = (float)clamp01(pos * 0.01);
                has_pos[sc] = true;
            }
        }
        sc++;
    }
    if (sc < 2) return false;
    if (!has_pos[0]) { stop_at[0] = 0.0f; has_pos[0] = true; }
    if (!has_pos[sc - 1]) { stop_at[sc - 1] = 1.0f; has_pos[sc - 1] = true; }
    for (int i = 1; i < sc - 1; i++) {
        if (!has_pos[i]) {
            int j = i + 1;
            while (j < sc && !has_pos[j]) j++;
            float a = stop_at[i - 1], b = stop_at[j];
            int span = j - (i - 1);
            for (int k = i; k < j; k++) {
                stop_at[k] = a + (b - a) * ((float)(k - (i - 1)) / (float)span);
                has_pos[k] = true;
            }
        }
    }
    st->bg_fill = is_lin ? CSS_FILL_LINEAR : CSS_FILL_RADIAL;
    memcpy(st->bg_geom, geom, sizeof(geom));
    st->bg_stop_count = (uint8_t)sc;
    for (int i = 0; i < sc; i++) {
        st->bg_stop_at[i] = stop_at[i];
        st->bg_stop_rgba[i] = stop_rgba[i];
    }
    return true;
}

static bool parse_box_shadow(const char *s, size_t len, const struct css_val_ctx *ctx,
    struct css_style *st) {
    trim_span(&s, &len);
    if (css_strcaseeq_n(s, len, "none")) {
        st->shadow_count = 0;
        return true;
    }
    const char *segs[CSS_PAINT_SHADOWS]; size_t slens[CSS_PAINT_SHADOWS];
    size_t n = split_comma(s, len, segs, slens, CSS_PAINT_SHADOWS);
    if (n == 0) return false;
    struct css_shadow out[CSS_PAINT_SHADOWS];
    uint8_t cnt = 0;
    for (size_t i = 0; i < n && cnt < CSS_PAINT_SHADOWS; i++) {
        const char *t[8]; size_t tl[8];
        size_t tn = split_ws_tokens(segs[i], slens[i], t, tl, 8);
        struct css_shadow sh;
        memset(&sh, 0, sizeof(sh));
        sh.rgba = ctx ? ctx->current_color : 0x000000ffu;
        float lens[4] = { 0, 0, 0, 0 };
        int ln = 0;
        for (size_t k = 0; k < tn; k++) {
            if (css_strcaseeq_n(t[k], tl[k], "inset")) {
                sh.inset = 1;
            } else {
                struct css_len l;
                uint32_t col = 0;
                if (ln < 4 && css_parse_len(t[k], tl[k], ctx, false, false, &l)) {
                    lens[ln++] = l.px;
                } else if (css_parse_color(t[k], tl[k], ctx, &col, NULL)) {
                    sh.rgba = col;
                }
            }
        }
        if (ln >= 2) {
            sh.x = lens[0]; sh.y = lens[1];
            sh.blur = lens[2] > 0 ? lens[2] : 0;
            sh.spread = lens[3];
            out[cnt++] = sh;
        }
    }
    if (cnt == 0) return false;
    st->shadow_count = cnt;
    memcpy(st->shadows, out, cnt * sizeof(*out));
    return true;
}

static bool parse_transform(const char *s, size_t len, const struct css_val_ctx *ctx,
    struct css_transform *tr) {
    trim_span(&s, &len);
    tr->active = false;
    tr->tx = (struct css_len){ 0, 0, CSS_LEN_PX };
    tr->ty = (struct css_len){ 0, 0, CSS_LEN_PX };
    tr->sx = 1.0f; tr->sy = 1.0f;
    tr->rotate_deg = 0.0f;
    if (css_strcaseeq_n(s, len, "none")) return true;

    const char *toks[12]; size_t tlens[12];
    size_t n = split_ws_tokens(s, len, toks, tlens, 12);
    if (n == 0) return false;
    bool any = false;
    for (size_t i = 0; i < n; i++) {
        const char *in = NULL; size_t il = 0;
        if (match_func(toks[i], tlens[i], "translate", &in, &il)) {
            const char *a[2]; size_t al[2];
            size_t an = split_comma(in, il, a, al, 2);
            if (an >= 1) {
                struct css_len l;
                if (css_parse_len(a[0], al[0], ctx, false, false, &l)) {
                    tr->tx.px += l.px; tr->tx.pct += l.pct; any = true;
                }
            }
            if (an >= 2) {
                struct css_len l;
                if (css_parse_len(a[1], al[1], ctx, false, false, &l)) {
                    tr->ty.px += l.px; tr->ty.pct += l.pct; any = true;
                }
            }
        } else if (match_func(toks[i], tlens[i], "translatex", &in, &il)) {
            struct css_len l;
            if (css_parse_len(in, il, ctx, false, false, &l)) {
                tr->tx.px += l.px; tr->tx.pct += l.pct; any = true;
            }
        } else if (match_func(toks[i], tlens[i], "translatey", &in, &il)) {
            struct css_len l;
            if (css_parse_len(in, il, ctx, false, false, &l)) {
                tr->ty.px += l.px; tr->ty.pct += l.pct; any = true;
            }
        } else if (match_func(toks[i], tlens[i], "scale", &in, &il)) {
            const char *a[2]; size_t al[2];
            size_t an = split_comma(in, il, a, al, 2);
            double sx = 1.0, sy = 1.0;
            if (an >= 1 && parse_number_or_pct(a[0], al[0], 1.0, &sx)) {
                sy = sx;
                if (an >= 2) parse_number_or_pct(a[1], al[1], 1.0, &sy);
                tr->sx *= (float)sx; tr->sy *= (float)sy; any = true;
            }
        } else if (match_func(toks[i], tlens[i], "scalex", &in, &il)) {
            double sx = 1.0;
            if (parse_number_or_pct(in, il, 1.0, &sx)) { tr->sx *= (float)sx; any = true; }
        } else if (match_func(toks[i], tlens[i], "scaley", &in, &il)) {
            double sy = 1.0;
            if (parse_number_or_pct(in, il, 1.0, &sy)) { tr->sy *= (float)sy; any = true; }
        } else if (match_func(toks[i], tlens[i], "rotate", &in, &il)) {
            double deg = 0.0;
            if (parse_angle_deg(in, il, &deg)) { tr->rotate_deg += (float)deg; any = true; }
        }
    }
    tr->active = any;
    return any;
}

static bool parse_grid_tracks(const char *s, size_t len, const struct css_val_ctx *ctx,
    struct css_len *out, uint8_t *count_out) {
    trim_span(&s, &len);
    *count_out = 0;
    if (css_strcaseeq_n(s, len, "none")) return true;
    const char *toks[CSS_MAX_GRID_TRACKS]; size_t tlens[CSS_MAX_GRID_TRACKS];
    size_t n = split_ws_tokens(s, len, toks, tlens, CSS_MAX_GRID_TRACKS);
    uint8_t c = 0;
    for (size_t i = 0; i < n && c < CSS_MAX_GRID_TRACKS; i++) {
        const char *in = NULL; size_t il = 0;
        if (match_func(toks[i], tlens[i], "repeat", &in, &il)) {
            const char *a[2]; size_t al[2];
            if (split_comma(in, il, a, al, 2) == 2) {
                double reps = 0;
                if (parse_number_or_pct(a[0], al[0], 1.0, &reps) && reps >= 1 && reps <= CSS_MAX_GRID_TRACKS) {
                    struct css_len sub[8]; uint8_t sub_n = 0;
                    if (parse_grid_tracks(a[1], al[1], ctx, sub, &sub_n) && sub_n > 0) {
                        for (int r = 0; r < (int)reps && c < CSS_MAX_GRID_TRACKS; r++)
                            for (uint8_t k = 0; k < sub_n && c < CSS_MAX_GRID_TRACKS; k++)
                                out[c++] = sub[k];
                    }
                }
            }
            continue;
        }
        if (css_strcaseeq_n(toks[i], tlens[i], "auto")) {
            out[c++] = (struct css_len){ 0, 0, CSS_LEN_AUTO };
        } else if (tlens[i] >= 3 && css_strcaseeq_n(toks[i] + tlens[i] - 2, 2, "fr")) {
            char buf[32];
            size_t nl = tlens[i] - 2;
            if (nl < sizeof(buf)) {
                memcpy(buf, toks[i], nl); buf[nl] = '\0';
                double fr = strtod(buf, NULL);
                if (isfinite(fr) && fr >= 0) out[c++] = (struct css_len){ (float)fr, 0, CSS_LEN_FR };
            }
        } else {
            struct css_len l;
            if (css_parse_len(toks[i], tlens[i], ctx, false, false, &l)) out[c++] = l;
        }
    }
    *count_out = c;
    return c > 0;
}

static bool parse_grid_placement(const char *s, size_t len, int16_t *start_out, int16_t *span_out) {
    trim_span(&s, &len);
    *start_out = 0; *span_out = 1;
    if (css_strcaseeq_n(s, len, "auto")) return true;

    const char *slash = memchr(s, '/', len);
    const char *left = s, *right = NULL;
    size_t ll = slash ? (size_t)(slash - s) : len;
    size_t rl = slash ? (len - ll - 1) : 0;
    if (slash) right = slash + 1;
    trim_span(&left, &ll);
    if (right) trim_span(&right, &rl);

    const char *t[3]; size_t tl[3];
    size_t tn = split_ws_tokens(left, ll, t, tl, 3);
    if (tn == 2 && css_strcaseeq_n(t[0], tl[0], "span")) {
        int sp = atoi(t[1]);
        if (sp >= 1 && sp <= CSS_MAX_GRID_TRACKS) *span_out = (int16_t)sp;
        return true;
    }
    if (tn == 1) {
        int st = atoi(t[0]);
        if (st >= 1 && st <= CSS_MAX_GRID_TRACKS) *start_out = (int16_t)st;
    }
    if (right && rl > 0) {
        size_t rn = split_ws_tokens(right, rl, t, tl, 3);
        if (rn == 2 && css_strcaseeq_n(t[0], tl[0], "span")) {
            int sp = atoi(t[1]);
            if (sp >= 1 && sp <= CSS_MAX_GRID_TRACKS) *span_out = (int16_t)sp;
        } else if (rn == 1) {
            int en = atoi(t[0]);
            if (en > *start_out && *start_out > 0) *span_out = (int16_t)(en - *start_out);
        }
    }
    return true;
}

static uint8_t parse_anim_prop_name(const char *s, size_t len) {
    trim_span(&s, &len);
    if (css_strcaseeq_n(s, len, "none")) return CSS_AP_NONE;
    if (css_strcaseeq_n(s, len, "all")) return CSS_AP_ALL;
    if (css_strcaseeq_n(s, len, "opacity")) return CSS_AP_OPACITY;
    if (css_strcaseeq_n(s, len, "color")) return CSS_AP_COLOR;
    if (css_strcaseeq_n(s, len, "background-color") || css_strcaseeq_n(s, len, "background"))
        return CSS_AP_BG_COLOR;
    if (css_strcaseeq_n(s, len, "border-color")) return CSS_AP_BORDER_COLOR;
    if (css_strcaseeq_n(s, len, "outline-color")) return CSS_AP_OUTLINE_COLOR;
    if (css_strcaseeq_n(s, len, "width")) return CSS_AP_WIDTH;
    if (css_strcaseeq_n(s, len, "height")) return CSS_AP_HEIGHT;
    if (css_strcaseeq_n(s, len, "top")) return CSS_AP_TOP;
    if (css_strcaseeq_n(s, len, "right")) return CSS_AP_RIGHT;
    if (css_strcaseeq_n(s, len, "bottom")) return CSS_AP_BOTTOM;
    if (css_strcaseeq_n(s, len, "left")) return CSS_AP_LEFT;
    if (css_strcaseeq_n(s, len, "padding-top")) return CSS_AP_PADDING_TOP;
    if (css_strcaseeq_n(s, len, "padding-right")) return CSS_AP_PADDING_RIGHT;
    if (css_strcaseeq_n(s, len, "padding-bottom")) return CSS_AP_PADDING_BOTTOM;
    if (css_strcaseeq_n(s, len, "padding-left")) return CSS_AP_PADDING_LEFT;
    if (css_strcaseeq_n(s, len, "margin-top")) return CSS_AP_MARGIN_TOP;
    if (css_strcaseeq_n(s, len, "margin-right")) return CSS_AP_MARGIN_RIGHT;
    if (css_strcaseeq_n(s, len, "margin-bottom")) return CSS_AP_MARGIN_BOTTOM;
    if (css_strcaseeq_n(s, len, "margin-left")) return CSS_AP_MARGIN_LEFT;
    if (css_strcaseeq_n(s, len, "border-width")) return CSS_AP_BORDER_WIDTH;
    if (css_strcaseeq_n(s, len, "border-radius")) return CSS_AP_BORDER_RADIUS;
    if (css_strcaseeq_n(s, len, "font-size")) return CSS_AP_FONT_SIZE;
    if (css_strcaseeq_n(s, len, "gap")) return CSS_AP_GAP;
    if (css_strcaseeq_n(s, len, "transform")) return CSS_AP_TRANSFORM;
    if (css_strcaseeq_n(s, len, "box-shadow")) return CSS_AP_BOX_SHADOW;
    return CSS_AP_NONE;
}

static uint8_t parse_align_kw(const char *s, size_t len, uint8_t fallback) {
    if (css_strcaseeq_n(s, len, "stretch")) return CSS_ALIGN_STRETCH;
    if (css_strcaseeq_n(s, len, "flex-start") || css_strcaseeq_n(s, len, "start")) return CSS_ALIGN_START;
    if (css_strcaseeq_n(s, len, "flex-end") || css_strcaseeq_n(s, len, "end")) return CSS_ALIGN_END;
    if (css_strcaseeq_n(s, len, "center")) return CSS_ALIGN_CENTER;
    if (css_strcaseeq_n(s, len, "baseline")) return CSS_ALIGN_BASELINE;
    if (css_strcaseeq_n(s, len, "space-between")) return CSS_ALIGN_SPACE_BETWEEN;
    if (css_strcaseeq_n(s, len, "space-around")) return CSS_ALIGN_SPACE_AROUND;
    if (css_strcaseeq_n(s, len, "space-evenly")) return CSS_ALIGN_SPACE_EVENLY;
    if (css_strcaseeq_n(s, len, "auto")) return CSS_ALIGN_AUTO;
    return fallback;
}

static uint8_t parse_overflow_kw(const char *s, size_t len) {
    if (css_strcaseeq_n(s, len, "hidden") || css_strcaseeq_n(s, len, "scroll") ||
        css_strcaseeq_n(s, len, "auto")) return CSS_OVF_HIDDEN;
    if (css_strcaseeq_n(s, len, "clip")) return CSS_OVF_CLIP;
    return CSS_OVF_VISIBLE;
}

static struct css_grid_def *alloc_grid_slot(struct css_doc *doc, struct css_style *st) {
    if (st->grid_slot >= 0 && st->grid_slot < CSS_MAX_GRID_DEFS)
        return &doc->grids[st->grid_slot];
    for (int i = 0; i < CSS_MAX_GRID_DEFS; i++) {
        if (!doc->grids[i].in_use) {
            memset(&doc->grids[i], 0, sizeof(doc->grids[i]));
            doc->grids[i].in_use = true;
            st->grid_slot = (int16_t)i;
            return &doc->grids[i];
        }
    }
    return NULL;
}

void css_style_init_defaults(struct css_style *st, const struct css_style *parent) {
    memset(st, 0, sizeof(*st));
    st->display = CSS_DISP_BLOCK;
    st->position = CSS_POS_STATIC;
    st->box_sizing = CSS_BOX_CONTENT;
    st->flex_dir = CSS_FDIR_ROW;
    st->flex_wrap = CSS_FWRAP_NOWRAP;
    st->justify_content = CSS_ALIGN_START;
    st->align_items = CSS_ALIGN_STRETCH;
    st->align_self = CSS_ALIGN_AUTO;
    st->align_content = CSS_ALIGN_STRETCH;
    st->z_index_auto = true;
    st->grid_slot = -1;
    st->grid_col_span = 1;
    st->grid_row_span = 1;

    st->width.kind = CSS_LEN_AUTO;
    st->height.kind = CSS_LEN_AUTO;
    st->min_width.kind = CSS_LEN_AUTO;
    st->min_height.kind = CSS_LEN_AUTO;
    st->max_width.kind = CSS_LEN_NONE;
    st->max_height.kind = CSS_LEN_NONE;
    st->flex_basis.kind = CSS_LEN_AUTO;
    st->flex_grow = 0.0f;
    st->flex_shrink = 1.0f;

    for (int i = 0; i < 4; i++) {
        st->margin[i] = (struct css_len){ 0, 0, CSS_LEN_PX };
        st->padding[i] = (struct css_len){ 0, 0, CSS_LEN_PX };
        st->inset[i] = (struct css_len){ 0, 0, CSS_LEN_AUTO };
        st->border_color[i] = 0x00000000u;
    }
    st->row_gap = (struct css_len){ 0, 0, CSS_LEN_PX };
    st->col_gap = (struct css_len){ 0, 0, CSS_LEN_PX };
    st->opacity = 1.0f;
    st->transform.sx = 1.0f;
    st->transform.sy = 1.0f;
    st->transform.origin_x = (struct css_len){ 0, 50.0f, CSS_LEN_PX };
    st->transform.origin_y = (struct css_len){ 0, 50.0f, CSS_LEN_PX };

    if (parent) {
        st->color = parent->color;
        memcpy(st->font_family, parent->font_family, sizeof(st->font_family));
        st->font_size = parent->font_size;
        st->font_weight = parent->font_weight;
        st->font_style = parent->font_style;
        st->line_height_is_mult = parent->line_height_is_mult;
        st->line_height_mult = parent->line_height_mult;
        st->line_height = parent->line_height_is_mult ?
            parent->font_size * parent->line_height_mult : parent->line_height;
        st->letter_spacing = parent->letter_spacing;
        st->text_align = parent->text_align;
        st->white_space = parent->white_space;
        st->text_transform = parent->text_transform;
        st->text_box_over = parent->text_box_over;
        st->text_box_under = parent->text_box_under;
        st->visibility = parent->visibility;
        st->pointer_events = parent->pointer_events;
        st->cursor = parent->cursor;
    } else {
        st->color = 0xffffffffu;
        snprintf(st->font_family, sizeof(st->font_family), "%s", "sans");
        st->font_size = 14.0f;
        st->font_weight = 400;
        st->line_height_is_mult = true;
        st->line_height_mult = 1.2f;
        st->line_height = 14.0f * 1.2f;
        st->cursor = "default";
    }
}

static void parse_4_sides_len(const char *s, size_t len, const struct css_val_ctx *ctx,
    bool allow_auto, struct css_len out[4]) {
    const char *t[4]; size_t tl[4];
    size_t n = split_ws_tokens(s, len, t, tl, 4);
    if (n == 0) return;
    struct css_len v[4];
    for (size_t i = 0; i < n; i++) {
        if (!css_parse_len(t[i], tl[i], ctx, allow_auto, false, &v[i])) return;
    }
    if (n == 1) { out[0] = out[1] = out[2] = out[3] = v[0]; }
    else if (n == 2) { out[0] = out[2] = v[0]; out[1] = out[3] = v[1]; }
    else if (n == 3) { out[0] = v[0]; out[1] = out[3] = v[1]; out[2] = v[2]; }
    else { out[0] = v[0]; out[1] = v[1]; out[2] = v[2]; out[3] = v[3]; }
}

static void apply_border_side(const char *s, size_t len, const struct css_val_ctx *ctx,
    struct css_style *st, int side_mask) {
    const char *t[4]; size_t tl[4];
    size_t n = split_ws_tokens(s, len, t, tl, 4);
    if (n == 0) return;
    float bw = 1.0f;
    uint8_t bs = CSS_BSTYLE_NONE;
    uint32_t bc = ctx ? ctx->current_color : st->color;
    bool bc_cur = true;
    bool got_w = false, got_c = false;
    for (size_t i = 0; i < n; i++) {
        if (css_strcaseeq_n(t[i], tl[i], "none") || css_strcaseeq_n(t[i], tl[i], "hidden")) {
            bs = CSS_BSTYLE_NONE; bw = 0.0f; got_w = true;
        } else if (css_strcaseeq_n(t[i], tl[i], "solid") || css_strcaseeq_n(t[i], tl[i], "dashed") ||
                   css_strcaseeq_n(t[i], tl[i], "dotted")) {
            bs = CSS_BSTYLE_SOLID;
        } else {
            struct css_len l;
            uint32_t col = 0; bool is_cur = false;
            if (!got_w && css_parse_len(t[i], tl[i], ctx, false, false, &l)) {
                bw = l.px > 0 ? l.px : 0; got_w = true;
            } else if (!got_c && css_parse_color(t[i], tl[i], ctx, &col, &is_cur)) {
                bc = col; bc_cur = is_cur; got_c = true;
            }
        }
    }
    for (int i = 0; i < 4; i++) {
        if (!(side_mask & (1 << i))) continue;
        st->border_style[i] = bs;
        st->border_width[i] = (bs == CSS_BSTYLE_NONE) ? 0.0f : bw;
        st->border_color[i] = bc;
        if (bc_cur) st->currentcolor_mask |= (uint8_t)(1u << (1 + i));
        else st->currentcolor_mask &= (uint8_t)~(1u << (1 + i));
    }
}

static void copy_font_family(struct css_style *st, const char *s, size_t len) {
    const char *segs[8]; size_t slens[8];
    size_t n = split_comma(s, len, segs, slens, 8);
    if (n == 0) return;
    char buf[CSS_MAX_FONT_LEN];
    size_t w = 0;
    for (size_t i = 0; i < n; i++) {
        const char *f = segs[i]; size_t fl = slens[i];
        trim_span(&f, &fl);
        if (fl >= 2 && ((f[0] == '\'' && f[fl - 1] == '\'') || (f[0] == '"' && f[fl - 1] == '"'))) {
            f++; fl -= 2;
        }
        if (fl == 0) continue;
        if (w > 0) {
            if (w + 2 >= sizeof(buf)) break;
            buf[w++] = ',';
            buf[w++] = ' ';
        }
        if (w + fl >= sizeof(buf)) fl = sizeof(buf) - 1 - w;
        if (fl == 0) break;
        memcpy(buf + w, f, fl);
        w += fl;
    }
    if (w == 0) return;
    buf[w] = '\0';
    memcpy(st->font_family, buf, w + 1);
}

bool css_apply_decl(struct css_doc *doc, int32_t node_idx, struct css_style *st,
    const struct css_decl *d, const struct css_val_ctx *ctx) {
    if (!d || !d->val || d->val_len == 0) return false;
    const char *v = d->val;
    size_t vlen = d->val_len;

    if (memchr(v, '(', vlen) != NULL) {
        size_t elen = 0;
        const char *vis[CSS_MAX_VAR_DEPTH + 2];
        if (!css_expand_vars(doc, node_idx, v, vlen,
                doc->var_buf_a, sizeof(doc->var_buf_a), &elen, vis, 0))
            return false;
        v = doc->var_buf_a;
        vlen = elen;
    }
    trim_span(&v, &vlen);
    if (vlen == 0) return false;

    if (css_strcaseeq_n(v, vlen, "inherit")) {

        return true;
    }

    switch (d->prop) {
    case CSS_PROP_DISPLAY:
        if (css_strcaseeq_n(v, vlen, "block")) st->display = CSS_DISP_BLOCK;
        else if (css_strcaseeq_n(v, vlen, "inline") || css_strcaseeq_n(v, vlen, "inline-block"))
            st->display = CSS_DISP_INLINE;
        else if (css_strcaseeq_n(v, vlen, "flex")) st->display = CSS_DISP_FLEX;
        else if (css_strcaseeq_n(v, vlen, "inline-flex")) st->display = CSS_DISP_INLINE_FLEX;
        else if (css_strcaseeq_n(v, vlen, "grid") || css_strcaseeq_n(v, vlen, "inline-grid"))
            st->display = CSS_DISP_GRID;
        else if (css_strcaseeq_n(v, vlen, "none")) st->display = CSS_DISP_NONE;
        break;
    case CSS_PROP_FLEX_DIRECTION:
        if (css_strcaseeq_n(v, vlen, "row")) st->flex_dir = CSS_FDIR_ROW;
        else if (css_strcaseeq_n(v, vlen, "row-reverse")) st->flex_dir = CSS_FDIR_ROW_REV;
        else if (css_strcaseeq_n(v, vlen, "column")) st->flex_dir = CSS_FDIR_COL;
        else if (css_strcaseeq_n(v, vlen, "column-reverse")) st->flex_dir = CSS_FDIR_COL_REV;
        break;
    case CSS_PROP_FLEX_WRAP:
        if (css_strcaseeq_n(v, vlen, "nowrap")) st->flex_wrap = CSS_FWRAP_NOWRAP;
        else if (css_strcaseeq_n(v, vlen, "wrap")) st->flex_wrap = CSS_FWRAP_WRAP;
        else if (css_strcaseeq_n(v, vlen, "wrap-reverse")) st->flex_wrap = CSS_FWRAP_WRAP_REV;
        break;
    case CSS_PROP_FLEX: {
        if (css_strcaseeq_n(v, vlen, "none")) {
            st->flex_grow = 0; st->flex_shrink = 0; st->flex_basis.kind = CSS_LEN_AUTO;
        } else if (css_strcaseeq_n(v, vlen, "auto")) {
            st->flex_grow = 1; st->flex_shrink = 1; st->flex_basis.kind = CSS_LEN_AUTO;
        } else if (css_strcaseeq_n(v, vlen, "initial")) {
            st->flex_grow = 0; st->flex_shrink = 1; st->flex_basis.kind = CSS_LEN_AUTO;
        } else {
            const char *t[3]; size_t tl[3];
            size_t n = split_ws_tokens(v, vlen, t, tl, 3);
            double g = 0, sh = 1;
            struct css_len b = { 0, 0, CSS_LEN_PX };
            if (n == 1) {
                if (parse_number_or_pct(t[0], tl[0], 100.0, &g) && t[0][tl[0] - 1] != '%') {
                    st->flex_grow = (float)g; st->flex_shrink = 1.0f; st->flex_basis = b;
                } else if (css_parse_len(t[0], tl[0], ctx, true, false, &b)) {
                    st->flex_grow = 1.0f; st->flex_shrink = 1.0f; st->flex_basis = b;
                }
            } else if (n == 2) {
                if (parse_number_or_pct(t[0], tl[0], 1.0, &g)) {
                    st->flex_grow = (float)g;
                    if (parse_number_or_pct(t[1], tl[1], 1.0, &sh) && t[1][tl[1] - 1] != '%') {
                        st->flex_shrink = (float)sh; st->flex_basis = b;
                    } else if (css_parse_len(t[1], tl[1], ctx, true, false, &b)) {
                        st->flex_shrink = 1.0f; st->flex_basis = b;
                    }
                }
            } else if (n >= 3) {
                if (parse_number_or_pct(t[0], tl[0], 1.0, &g) &&
                    parse_number_or_pct(t[1], tl[1], 1.0, &sh) &&
                    css_parse_len(t[2], tl[2], ctx, true, false, &b)) {
                    st->flex_grow = (float)g; st->flex_shrink = (float)sh; st->flex_basis = b;
                }
            }
        }
        break;
    }
    case CSS_PROP_FLEX_GROW: {
        double g = 0;
        if (parse_number_or_pct(v, vlen, 1.0, &g) && g >= 0) st->flex_grow = (float)g;
        break;
    }
    case CSS_PROP_FLEX_SHRINK: {
        double sh = 1;
        if (parse_number_or_pct(v, vlen, 1.0, &sh) && sh >= 0) st->flex_shrink = (float)sh;
        break;
    }
    case CSS_PROP_FLEX_BASIS:
        css_parse_len(v, vlen, ctx, true, false, &st->flex_basis);
        break;
    case CSS_PROP_ORDER: {
        double o = 0;
        if (parse_number_or_pct(v, vlen, 1.0, &o)) st->order = (int32_t)o;
        break;
    }
    case CSS_PROP_GAP: {
        const char *t[2]; size_t tl[2];
        size_t n = split_ws_tokens(v, vlen, t, tl, 2);
        struct css_len r, c;
        if (n >= 1 && css_parse_len(t[0], tl[0], ctx, false, false, &r)) {
            st->row_gap = r;
            if (n >= 2 && css_parse_len(t[1], tl[1], ctx, false, false, &c)) st->col_gap = c;
            else st->col_gap = r;
        }
        break;
    }
    case CSS_PROP_ROW_GAP: css_parse_len(v, vlen, ctx, false, false, &st->row_gap); break;
    case CSS_PROP_COLUMN_GAP: css_parse_len(v, vlen, ctx, false, false, &st->col_gap); break;
    case CSS_PROP_JUSTIFY_CONTENT: st->justify_content = parse_align_kw(v, vlen, st->justify_content); break;
    case CSS_PROP_ALIGN_ITEMS: st->align_items = parse_align_kw(v, vlen, st->align_items); break;
    case CSS_PROP_ALIGN_SELF: st->align_self = parse_align_kw(v, vlen, st->align_self); break;
    case CSS_PROP_ALIGN_CONTENT: st->align_content = parse_align_kw(v, vlen, st->align_content); break;
    case CSS_PROP_PLACE_ITEMS: {
        const char *t[2]; size_t tl[2];
        size_t n = split_ws_tokens(v, vlen, t, tl, 2);
        if (n >= 1) {
            st->align_items = parse_align_kw(t[0], tl[0], st->align_items);
            st->justify_content = parse_align_kw(n >= 2 ? t[1] : t[0], n >= 2 ? tl[1] : tl[0], st->justify_content);
        }
        break;
    }
    case CSS_PROP_GRID_TEMPLATE_COLUMNS: {
        struct css_grid_def *g = alloc_grid_slot(doc, st);
        if (g) parse_grid_tracks(v, vlen, ctx, g->cols, &g->col_count);
        break;
    }
    case CSS_PROP_GRID_TEMPLATE_ROWS: {
        struct css_grid_def *g = alloc_grid_slot(doc, st);
        if (g) parse_grid_tracks(v, vlen, ctx, g->rows, &g->row_count);
        break;
    }
    case CSS_PROP_GRID_COLUMN: parse_grid_placement(v, vlen, &st->grid_col_start, &st->grid_col_span); break;
    case CSS_PROP_GRID_ROW: parse_grid_placement(v, vlen, &st->grid_row_start, &st->grid_row_span); break;

    case CSS_PROP_WIDTH: css_parse_len(v, vlen, ctx, true, false, &st->width); break;
    case CSS_PROP_HEIGHT: css_parse_len(v, vlen, ctx, true, false, &st->height); break;
    case CSS_PROP_MIN_WIDTH: css_parse_len(v, vlen, ctx, true, false, &st->min_width); break;
    case CSS_PROP_MAX_WIDTH: css_parse_len(v, vlen, ctx, false, true, &st->max_width); break;
    case CSS_PROP_MIN_HEIGHT: css_parse_len(v, vlen, ctx, true, false, &st->min_height); break;
    case CSS_PROP_MAX_HEIGHT: css_parse_len(v, vlen, ctx, false, true, &st->max_height); break;
    case CSS_PROP_ASPECT_RATIO: {
        if (css_strcaseeq_n(v, vlen, "auto")) { st->aspect_ratio = 0.0f; break; }
        const char *sl = memchr(v, '/', vlen);
        if (sl) {
            double a = 0, b = 0;
            if (parse_number_or_pct(v, (size_t)(sl - v), 1.0, &a) &&
                parse_number_or_pct(sl + 1, vlen - (size_t)(sl - v) - 1, 1.0, &b) &&
                a > 0 && b > 0)
                st->aspect_ratio = (float)(a / b);
        } else {
            double a = 0;
            if (parse_number_or_pct(v, vlen, 1.0, &a) && a > 0) st->aspect_ratio = (float)a;
        }
        break;
    }
    case CSS_PROP_BOX_SIZING:
        if (css_strcaseeq_n(v, vlen, "border-box")) st->box_sizing = CSS_BOX_BORDER;
        else if (css_strcaseeq_n(v, vlen, "content-box")) st->box_sizing = CSS_BOX_CONTENT;
        break;
    case CSS_PROP_MARGIN: parse_4_sides_len(v, vlen, ctx, true, st->margin); break;
    case CSS_PROP_MARGIN_TOP: css_parse_len(v, vlen, ctx, true, false, &st->margin[0]); break;
    case CSS_PROP_MARGIN_RIGHT: css_parse_len(v, vlen, ctx, true, false, &st->margin[1]); break;
    case CSS_PROP_MARGIN_BOTTOM: css_parse_len(v, vlen, ctx, true, false, &st->margin[2]); break;
    case CSS_PROP_MARGIN_LEFT: css_parse_len(v, vlen, ctx, true, false, &st->margin[3]); break;
    case CSS_PROP_PADDING: parse_4_sides_len(v, vlen, ctx, false, st->padding); break;
    case CSS_PROP_PADDING_TOP: css_parse_len(v, vlen, ctx, false, false, &st->padding[0]); break;
    case CSS_PROP_PADDING_RIGHT: css_parse_len(v, vlen, ctx, false, false, &st->padding[1]); break;
    case CSS_PROP_PADDING_BOTTOM: css_parse_len(v, vlen, ctx, false, false, &st->padding[2]); break;
    case CSS_PROP_PADDING_LEFT: css_parse_len(v, vlen, ctx, false, false, &st->padding[3]); break;

    case CSS_PROP_POSITION:
        if (css_strcaseeq_n(v, vlen, "static")) st->position = CSS_POS_STATIC;
        else if (css_strcaseeq_n(v, vlen, "relative")) st->position = CSS_POS_RELATIVE;
        else if (css_strcaseeq_n(v, vlen, "absolute")) st->position = CSS_POS_ABSOLUTE;
        else if (css_strcaseeq_n(v, vlen, "fixed")) st->position = CSS_POS_FIXED;
        break;
    case CSS_PROP_INSET: parse_4_sides_len(v, vlen, ctx, true, st->inset); break;
    case CSS_PROP_TOP: css_parse_len(v, vlen, ctx, true, false, &st->inset[0]); break;
    case CSS_PROP_RIGHT: css_parse_len(v, vlen, ctx, true, false, &st->inset[1]); break;
    case CSS_PROP_BOTTOM: css_parse_len(v, vlen, ctx, true, false, &st->inset[2]); break;
    case CSS_PROP_LEFT: css_parse_len(v, vlen, ctx, true, false, &st->inset[3]); break;
    case CSS_PROP_Z_INDEX:
        if (css_strcaseeq_n(v, vlen, "auto")) { st->z_index_auto = true; st->z_index = 0; }
        else {
            double z = 0;
            if (parse_number_or_pct(v, vlen, 1.0, &z)) { st->z_index_auto = false; st->z_index = (int32_t)z; }
        }
        break;
    case CSS_PROP_OVERFLOW: {
        const char *t[2]; size_t tl[2];
        size_t n = split_ws_tokens(v, vlen, t, tl, 2);
        if (n >= 1) {
            st->overflow_x = parse_overflow_kw(t[0], tl[0]);
            st->overflow_y = (n >= 2) ? parse_overflow_kw(t[1], tl[1]) : st->overflow_x;
        }
        break;
    }
    case CSS_PROP_OVERFLOW_X: st->overflow_x = parse_overflow_kw(v, vlen); break;
    case CSS_PROP_OVERFLOW_Y: st->overflow_y = parse_overflow_kw(v, vlen); break;

    case CSS_PROP_BORDER: apply_border_side(v, vlen, ctx, st, 0x0f); break;
    case CSS_PROP_BORDER_TOP: apply_border_side(v, vlen, ctx, st, 0x01); break;
    case CSS_PROP_BORDER_RIGHT: apply_border_side(v, vlen, ctx, st, 0x02); break;
    case CSS_PROP_BORDER_BOTTOM: apply_border_side(v, vlen, ctx, st, 0x04); break;
    case CSS_PROP_BORDER_LEFT: apply_border_side(v, vlen, ctx, st, 0x08); break;
    case CSS_PROP_BORDER_WIDTH: {
        struct css_len bw[4] = {{0}};
        parse_4_sides_len(v, vlen, ctx, false, bw);
        for (int i = 0; i < 4; i++) st->border_width[i] = bw[i].px > 0 ? bw[i].px : 0;
        break;
    }
    case CSS_PROP_BORDER_TOP_WIDTH:
    case CSS_PROP_BORDER_RIGHT_WIDTH:
    case CSS_PROP_BORDER_BOTTOM_WIDTH:
    case CSS_PROP_BORDER_LEFT_WIDTH: {
        struct css_len l;
        if (css_parse_len(v, vlen, ctx, false, false, &l))
            st->border_width[d->prop - CSS_PROP_BORDER_TOP_WIDTH] = l.px > 0 ? l.px : 0;
        break;
    }
    case CSS_PROP_BORDER_COLOR: {
        uint32_t col = 0; bool cur = false;
        if (css_parse_color(v, vlen, ctx, &col, &cur)) {
            for (int i = 0; i < 4; i++) {
                st->border_color[i] = col;
                if (cur) st->currentcolor_mask |= (uint8_t)(1u << (1 + i));
                else st->currentcolor_mask &= (uint8_t)~(1u << (1 + i));
            }
        }
        break;
    }
    case CSS_PROP_BORDER_TOP_COLOR:
    case CSS_PROP_BORDER_RIGHT_COLOR:
    case CSS_PROP_BORDER_BOTTOM_COLOR:
    case CSS_PROP_BORDER_LEFT_COLOR: {
        uint32_t col = 0; bool cur = false;
        if (css_parse_color(v, vlen, ctx, &col, &cur)) {
            int side = d->prop - CSS_PROP_BORDER_TOP_COLOR;
            st->border_color[side] = col;
            if (cur) st->currentcolor_mask |= (uint8_t)(1u << (1 + side));
            else st->currentcolor_mask &= (uint8_t)~(1u << (1 + side));
        }
        break;
    }
    case CSS_PROP_BORDER_STYLE: {
        uint8_t bs = css_strcaseeq_n(v, vlen, "none") ? CSS_BSTYLE_NONE : CSS_BSTYLE_SOLID;
        for (int i = 0; i < 4; i++) st->border_style[i] = bs;
        break;
    }
    case CSS_PROP_BORDER_TOP_STYLE:
    case CSS_PROP_BORDER_RIGHT_STYLE:
    case CSS_PROP_BORDER_BOTTOM_STYLE:
    case CSS_PROP_BORDER_LEFT_STYLE: {
        int side = d->prop - CSS_PROP_BORDER_TOP_STYLE;
        st->border_style[side] = css_strcaseeq_n(v, vlen, "none") ? CSS_BSTYLE_NONE : CSS_BSTYLE_SOLID;
        break;
    }
    case CSS_PROP_BORDER_RADIUS: {

        const char *slash = memchr(v, '/', vlen);
        size_t rlen = slash ? (size_t)(slash - v) : vlen;
        const char *t[4]; size_t tl[4];
        size_t n = split_ws_tokens(v, rlen, t, tl, 4);
        float maxr = 0.0f;
        bool any = false;
        for (size_t i = 0; i < n; i++) {
            struct css_len l;
            if (css_parse_len(t[i], tl[i], ctx, false, false, &l)) {

                float rv = (l.pct > 0 && l.px == 0) ? (l.pct >= 50.0f ? 9999.0f : l.pct) : l.px;
                if (!any || rv > maxr) { maxr = rv; any = true; }
            }
        }
        if (any) st->border_radius = maxr > 0 ? maxr : 0;
        break;
    }
    case CSS_PROP_BACKGROUND: {
        if (css_strcaseeq_n(v, vlen, "none") || css_strcaseeq_n(v, vlen, "transparent")) {
            st->bg_color = 0;
            st->bg_fill = CSS_FILL_SOLID;
            st->bg_stop_count = 0;
            st->currentcolor_mask &= (uint8_t)~1u;
            break;
        }
        if (parse_gradient(v, vlen, ctx, st)) {
            st->bg_color = 0;
            break;
        }
        uint32_t col = 0; bool cur = false;
        if (css_parse_color(v, vlen, ctx, &col, &cur)) {
            st->bg_color = col;
            st->bg_fill = CSS_FILL_SOLID;
            st->bg_stop_count = 0;
            if (cur) st->currentcolor_mask |= 1u; else st->currentcolor_mask &= (uint8_t)~1u;
            break;
        }

        const char *t[6]; size_t tl[6];
        size_t n = split_ws_tokens(v, vlen, t, tl, 6);
        st->bg_fill = CSS_FILL_SOLID; st->bg_stop_count = 0;
        for (size_t i = 0; i < n; i++) {
            if (parse_gradient(t[i], tl[i], ctx, st)) continue;
            if (css_parse_color(t[i], tl[i], ctx, &col, &cur)) {
                st->bg_color = col;
                if (cur) st->currentcolor_mask |= 1u; else st->currentcolor_mask &= (uint8_t)~1u;
            }
        }
        break;
    }
    case CSS_PROP_BACKGROUND_COLOR: {
        uint32_t col = 0; bool cur = false;
        if (css_parse_color(v, vlen, ctx, &col, &cur)) {
            st->bg_color = col;
            if (cur) st->currentcolor_mask |= 1u; else st->currentcolor_mask &= (uint8_t)~1u;
        }
        break;
    }
    case CSS_PROP_BACKGROUND_IMAGE:
        if (css_strcaseeq_n(v, vlen, "none")) { st->bg_fill = CSS_FILL_SOLID; st->bg_stop_count = 0; }
        else parse_gradient(v, vlen, ctx, st);
        break;
    case CSS_PROP_BOX_SHADOW:
        parse_box_shadow(v, vlen, ctx, st);
        break;
    case CSS_PROP_OUTLINE: {
        const char *t[4]; size_t tl[4];
        size_t n = split_ws_tokens(v, vlen, t, tl, 4);
        st->outline_style = CSS_BSTYLE_NONE;
        st->outline_width = 0;
        st->outline_color = ctx ? ctx->current_color : st->color;
        for (size_t i = 0; i < n; i++) {
            if (css_strcaseeq_n(t[i], tl[i], "none")) { st->outline_style = CSS_BSTYLE_NONE; st->outline_width = 0; }
            else if (css_strcaseeq_n(t[i], tl[i], "solid") || css_strcaseeq_n(t[i], tl[i], "dashed")) {
                st->outline_style = CSS_BSTYLE_SOLID;
                if (st->outline_width == 0) st->outline_width = 1.0f;
            } else {
                struct css_len l; uint32_t col = 0; bool cur = false;
                if (css_parse_len(t[i], tl[i], ctx, false, false, &l)) st->outline_width = l.px > 0 ? l.px : 0;
                else if (css_parse_color(t[i], tl[i], ctx, &col, &cur)) {
                    st->outline_color = col;
                    if (cur) st->currentcolor_mask |= (1u << 5);
                    else st->currentcolor_mask &= (uint8_t)~(1u << 5);
                }
            }
        }
        break;
    }
    case CSS_PROP_OUTLINE_WIDTH: {
        struct css_len l;
        if (css_parse_len(v, vlen, ctx, false, false, &l)) st->outline_width = l.px > 0 ? l.px : 0;
        break;
    }
    case CSS_PROP_OUTLINE_COLOR: {
        uint32_t col = 0; bool cur = false;
        if (css_parse_color(v, vlen, ctx, &col, &cur)) {
            st->outline_color = col;
            if (cur) st->currentcolor_mask |= (1u << 5);
            else st->currentcolor_mask &= (uint8_t)~(1u << 5);
        }
        break;
    }
    case CSS_PROP_OUTLINE_STYLE:
        st->outline_style = css_strcaseeq_n(v, vlen, "none") ? CSS_BSTYLE_NONE : CSS_BSTYLE_SOLID;
        break;
    case CSS_PROP_OUTLINE_OFFSET: {
        struct css_len l;
        if (css_parse_len(v, vlen, ctx, false, false, &l)) st->outline_offset = l.px;
        break;
    }
    case CSS_PROP_OPACITY: {
        double o = 1.0;
        if (parse_number_or_pct(v, vlen, 1.0, &o)) st->opacity = (float)clamp01(o);
        break;
    }
    case CSS_PROP_VISIBILITY:
        st->visibility = (css_strcaseeq_n(v, vlen, "hidden") || css_strcaseeq_n(v, vlen, "collapse")) ? 1 : 0;
        break;
    case CSS_PROP_POINTER_EVENTS:
        st->pointer_events = css_strcaseeq_n(v, vlen, "none") ? 1 : 0;
        break;
    case CSS_PROP_CURSOR: {
        static const char *const cursors[] = {
            "default", "context-menu", "help", "pointer", "progress", "wait",
            "cell", "crosshair", "text", "vertical-text", "alias", "copy",
            "move", "no-drop", "not-allowed", "grab", "grabbing", "e-resize",
            "n-resize", "ne-resize", "nw-resize", "s-resize", "se-resize",
            "sw-resize", "w-resize", "ew-resize", "ns-resize", "nesw-resize",
            "nwse-resize", "col-resize", "row-resize", "all-scroll",
            "zoom-in", "zoom-out"
        };
        st->cursor = "default";
        for (size_t ci = 0; ci < sizeof(cursors) / sizeof(cursors[0]); ci++) {
            if (css_strcaseeq_n(v, vlen, cursors[ci])) { st->cursor = cursors[ci]; break; }
        }
        break;
    }
    case CSS_PROP_BACKDROP_FILTER: {
        if (css_strcaseeq_n(v, vlen, "none")) { st->backdrop_blur = 0.0f; break; }
        const char *t[6]; size_t tl[6];
        size_t n = split_ws_tokens(v, vlen, t, tl, 6);
        for (size_t i = 0; i < n; i++) {
            const char *in = NULL; size_t il = 0;
            if (match_func(t[i], tl[i], "blur", &in, &il)) {
                struct css_len l;
                if (css_parse_len(in, il, ctx, false, false, &l) && l.px >= 0)
                    st->backdrop_blur = l.px;
            }
        }
        break;
    }

    case CSS_PROP_COLOR: {
        uint32_t col = 0; bool cur = false;
        if (css_parse_color(v, vlen, ctx, &col, &cur) && !cur) st->color = col;
        break;
    }
    case CSS_PROP_FONT: {

        const char *t[8]; size_t tl[8];
        size_t n = split_ws_tokens(v, vlen, t, tl, 8);
        size_t idx = 0;
        while (idx < n) {
            if (css_strcaseeq_n(t[idx], tl[idx], "italic") || css_strcaseeq_n(t[idx], tl[idx], "oblique")) {
                st->font_style = 1; idx++; continue;
            }
            if (css_strcaseeq_n(t[idx], tl[idx], "bold")) { st->font_weight = 700; idx++; continue; }
            if (css_strcaseeq_n(t[idx], tl[idx], "normal")) { idx++; continue; }

            double w = 0;
            if (parse_number_or_pct(t[idx], tl[idx], 1.0, &w) && w >= 100 && w <= 900 && t[idx][tl[idx] - 1] != '%') {
                st->font_weight = (int16_t)w; idx++; continue;
            }
            break;
        }
        if (idx < n) {
            const char *sl = memchr(t[idx], '/', tl[idx]);
            const char *fsp = t[idx];
            size_t fsl = sl ? (size_t)(sl - t[idx]) : tl[idx];
            struct css_val_ctx fctx = *ctx;
            fctx.font_size = ctx->parent_font_size;
            struct css_len fs;
            if (css_parse_len(fsp, fsl, &fctx, false, false, &fs)) {
                double fpx = css_resolve_len(fs, ctx->parent_font_size);
                if (fpx > 0) st->font_size = (float)fpx;
            }
            if (sl) {
                const char *lhp = sl + 1;
                size_t lhl = tl[idx] - fsl - 1;
                double mult = 0;
                struct css_len lhl_v;
                if (parse_number_or_pct(lhp, lhl, 1.0, &mult) && lhp[lhl - 1] != '%') {
                    st->line_height_is_mult = true;
                    st->line_height_mult = (float)mult;
                    st->line_height = st->font_size * (float)mult;
                } else if (css_parse_len(lhp, lhl, ctx, false, false, &lhl_v)) {
                    st->line_height_is_mult = false;
                    st->line_height = (float)css_resolve_len(lhl_v, st->font_size);
                }
            }
            idx++;
            if (idx < n) {
                const char *fam = t[idx];
                size_t faml = (size_t)((v + vlen) - fam);
                copy_font_family(st, fam, faml);
            }
        }
        break;
    }
    case CSS_PROP_FONT_FAMILY: copy_font_family(st, v, vlen); break;
    case CSS_PROP_FONT_SIZE: {
        struct css_val_ctx fctx = *ctx;
        fctx.font_size = ctx->parent_font_size;
        struct css_len fs;
        if (css_parse_len(v, vlen, &fctx, false, false, &fs)) {
            double fpx = css_resolve_len(fs, ctx->parent_font_size);
            if (fpx > 0) {
                st->font_size = (float)fpx;
                if (st->line_height_is_mult) st->line_height = st->font_size * st->line_height_mult;
            }
        }
        break;
    }
    case CSS_PROP_FONT_WEIGHT: {
        if (css_strcaseeq_n(v, vlen, "normal")) st->font_weight = 400;
        else if (css_strcaseeq_n(v, vlen, "bold")) st->font_weight = 700;
        else {
            double w = 400;
            if (parse_number_or_pct(v, vlen, 1.0, &w) && w >= 1 && w <= 1000) st->font_weight = (int16_t)w;
        }
        break;
    }
    case CSS_PROP_FONT_STYLE:
        st->font_style = (css_strcaseeq_n(v, vlen, "italic") || css_strcaseeq_n(v, vlen, "oblique")) ? 1 : 0;
        break;
    case CSS_PROP_LINE_HEIGHT: {
        if (css_strcaseeq_n(v, vlen, "normal")) {
            st->line_height_is_mult = true; st->line_height_mult = 1.2f;
            st->line_height = st->font_size * 1.2f;
        } else {
            double mult = 0;
            struct css_len lh;
            if (parse_number_or_pct(v, vlen, 1.0, &mult) && v[vlen - 1] != '%') {
                st->line_height_is_mult = true; st->line_height_mult = (float)mult;
                st->line_height = st->font_size * (float)mult;
            } else if (css_parse_len(v, vlen, ctx, false, false, &lh)) {
                st->line_height_is_mult = false;
                st->line_height = (float)css_resolve_len(lh, st->font_size);
            }
        }
        break;
    }
    case CSS_PROP_LETTER_SPACING: {
        if (css_strcaseeq_n(v, vlen, "normal")) st->letter_spacing = 0.0f;
        else {
            struct css_len l;
            if (css_parse_len(v, vlen, ctx, false, false, &l)) st->letter_spacing = l.px;
        }
        break;
    }
    case CSS_PROP_TEXT_ALIGN:
        if (css_strcaseeq_n(v, vlen, "center")) st->text_align = CSS_TALIGN_CENTER;
        else if (css_strcaseeq_n(v, vlen, "right") || css_strcaseeq_n(v, vlen, "end")) st->text_align = CSS_TALIGN_RIGHT;
        else st->text_align = CSS_TALIGN_LEFT;
        break;
    case CSS_PROP_WHITE_SPACE:
        if (css_strcaseeq_n(v, vlen, "nowrap")) st->white_space = CSS_WS_NOWRAP;
        else if (css_strcaseeq_n(v, vlen, "pre") || css_strcaseeq_n(v, vlen, "pre-wrap")) st->white_space = CSS_WS_PRE;
        else st->white_space = CSS_WS_NORMAL;
        break;
    case CSS_PROP_TEXT_OVERFLOW:
        st->text_overflow = css_strcaseeq_n(v, vlen, "ellipsis") ? 1 : 0;
        break;
    case CSS_PROP_TEXT_BOX:
    case CSS_PROP_TEXT_BOX_TRIM:
    case CSS_PROP_TEXT_BOX_EDGE: {
        const char *t[3]; size_t tl[3];
        size_t n = split_ws_tokens(v, vlen, t, tl, 3);
        int trim = -1, over = -1, under = -1;
        bool ok = n > 0;
        for (size_t i = 0; i < n && ok; i++) {
            if (css_strcaseeq_n(t[i], tl[i], "none") || css_strcaseeq_n(t[i], tl[i], "normal")) trim = 0;
            else if (css_strcaseeq_n(t[i], tl[i], "trim-start")) trim = CSS_TBOX_TRIM_START;
            else if (css_strcaseeq_n(t[i], tl[i], "trim-end")) trim = CSS_TBOX_TRIM_END;
            else if (css_strcaseeq_n(t[i], tl[i], "trim-both")) trim = CSS_TBOX_TRIM_START | CSS_TBOX_TRIM_END;
            else if (css_strcaseeq_n(t[i], tl[i], "auto") && over < 0) over = under = CSS_TBOX_EDGE_TEXT;
            else if (css_strcaseeq_n(t[i], tl[i], "text")) {
                if (over < 0) over = CSS_TBOX_EDGE_TEXT; else under = CSS_TBOX_EDGE_TEXT;
            } else if (css_strcaseeq_n(t[i], tl[i], "cap") && over < 0) over = CSS_TBOX_EDGE_CAP;
            else if (css_strcaseeq_n(t[i], tl[i], "ex") && over < 0) over = CSS_TBOX_EDGE_EX;
            else if (css_strcaseeq_n(t[i], tl[i], "alphabetic") && over >= 0) under = CSS_TBOX_EDGE_ALPHABETIC;
            else ok = false;
        }
        if (!ok) break;
        if (d->prop != CSS_PROP_TEXT_BOX_EDGE && trim >= 0) st->text_box_trim = (uint8_t)trim;
        else if (d->prop == CSS_PROP_TEXT_BOX && over >= 0) st->text_box_trim = CSS_TBOX_TRIM_START | CSS_TBOX_TRIM_END;
        if (d->prop == CSS_PROP_TEXT_BOX && trim == 0 && over < 0) over = under = CSS_TBOX_EDGE_TEXT;
        if (d->prop != CSS_PROP_TEXT_BOX_TRIM && over >= 0) {
            st->text_box_over = (uint8_t)over;
            st->text_box_under = (uint8_t)(under >= 0 ? under :
                over == CSS_TBOX_EDGE_TEXT ? CSS_TBOX_EDGE_TEXT : CSS_TBOX_EDGE_ALPHABETIC);
        }
        break;
    }
    case CSS_PROP_TEXT_TRANSFORM:
        if (css_strcaseeq_n(v, vlen, "uppercase")) st->text_transform = CSS_TTRANS_UPPER;
        else if (css_strcaseeq_n(v, vlen, "lowercase")) st->text_transform = CSS_TTRANS_LOWER;
        else if (css_strcaseeq_n(v, vlen, "capitalize")) st->text_transform = CSS_TTRANS_CAP;
        else st->text_transform = CSS_TTRANS_NONE;
        break;

    case CSS_PROP_TRANSFORM:
        parse_transform(v, vlen, ctx, &st->transform);
        break;
    case CSS_PROP_TRANSFORM_ORIGIN: {
        const char *t[2]; size_t tl[2];
        size_t n = split_ws_tokens(v, vlen, t, tl, 2);
        for (size_t i = 0; i < n; i++) {
            struct css_len *dst = (i == 0) ? &st->transform.origin_x : &st->transform.origin_y;
            if (css_strcaseeq_n(t[i], tl[i], "left") || css_strcaseeq_n(t[i], tl[i], "top"))
                *dst = (struct css_len){ 0, 0, CSS_LEN_PX };
            else if (css_strcaseeq_n(t[i], tl[i], "center"))
                *dst = (struct css_len){ 0, 50, CSS_LEN_PX };
            else if (css_strcaseeq_n(t[i], tl[i], "right") || css_strcaseeq_n(t[i], tl[i], "bottom"))
                *dst = (struct css_len){ 0, 100, CSS_LEN_PX };
            else css_parse_len(t[i], tl[i], ctx, false, false, dst);
        }
        break;
    }

    case CSS_PROP_TRANSITION: {
        st->trans_count = 0;
        if (css_strcaseeq_n(v, vlen, "none")) break;
        const char *segs[CSS_MAX_TRANSITIONS]; size_t slens[CSS_MAX_TRANSITIONS];
        size_t n = split_comma(v, vlen, segs, slens, CSS_MAX_TRANSITIONS);
        for (size_t i = 0; i < n && st->trans_count < CSS_MAX_TRANSITIONS; i++) {
            const char *t[6]; size_t tl[6];
            size_t tn = split_ws_tokens(segs[i], slens[i], t, tl, 6);
            struct css_trans_spec sp;
            memset(&sp, 0, sizeof(sp));
            sp.prop = CSS_AP_ALL;
            sp.timing.kind = CSS_TIMING_EASE;
            int times = 0;
            for (size_t k = 0; k < tn; k++) {
                float sec = 0;
                struct css_timing tm;
                if (parse_time_sec(t[k], tl[k], &sec)) {
                    if (times == 0) sp.duration = sec > 0 ? sec : 0;
                    else if (times == 1) sp.delay = sec;
                    times++;
                } else if (parse_timing(t[k], tl[k], &tm)) {
                    sp.timing = tm;
                } else {
                    sp.prop = parse_anim_prop_name(t[k], tl[k]);
                }
            }
            if (sp.prop != CSS_AP_NONE) st->trans[st->trans_count++] = sp;
        }
        break;
    }
    case CSS_PROP_TRANSITION_PROPERTY: {
        st->trans_count = 0;
        const char *segs[CSS_MAX_TRANSITIONS]; size_t slens[CSS_MAX_TRANSITIONS];
        size_t n = split_comma(v, vlen, segs, slens, CSS_MAX_TRANSITIONS);
        for (size_t i = 0; i < n; i++) {
            uint8_t ap = parse_anim_prop_name(segs[i], slens[i]);
            if (ap != CSS_AP_NONE) {
                st->trans[st->trans_count].prop = ap;
                st->trans_count++;
            }
        }
        break;
    }
    case CSS_PROP_TRANSITION_DURATION: {
        const char *segs[CSS_MAX_TRANSITIONS]; size_t slens[CSS_MAX_TRANSITIONS];
        size_t n = split_comma(v, vlen, segs, slens, CSS_MAX_TRANSITIONS);
        if (st->trans_count == 0 && n > 0) { st->trans_count = 1; st->trans[0].prop = CSS_AP_ALL; }
        for (size_t i = 0; i < st->trans_count && n > 0; i++) {
            float sec = 0;
            if (parse_time_sec(segs[i % n], slens[i % n], &sec))
                st->trans[i].duration = sec > 0 ? sec : 0;
        }
        break;
    }
    case CSS_PROP_TRANSITION_TIMING_FUNCTION: {
        const char *segs[CSS_MAX_TRANSITIONS]; size_t slens[CSS_MAX_TRANSITIONS];
        size_t n = split_comma(v, vlen, segs, slens, CSS_MAX_TRANSITIONS);
        for (size_t i = 0; i < st->trans_count && n > 0; i++)
            parse_timing(segs[i % n], slens[i % n], &st->trans[i].timing);
        break;
    }
    case CSS_PROP_TRANSITION_DELAY: {
        const char *segs[CSS_MAX_TRANSITIONS]; size_t slens[CSS_MAX_TRANSITIONS];
        size_t n = split_comma(v, vlen, segs, slens, CSS_MAX_TRANSITIONS);
        for (size_t i = 0; i < st->trans_count && n > 0; i++)
            parse_time_sec(segs[i % n], slens[i % n], &st->trans[i].delay);
        break;
    }

    case CSS_PROP_ANIMATION: {
        st->anim_count = 0;
        if (css_strcaseeq_n(v, vlen, "none")) break;
        const char *segs[CSS_MAX_ANIMATIONS]; size_t slens[CSS_MAX_ANIMATIONS];
        size_t n = split_comma(v, vlen, segs, slens, CSS_MAX_ANIMATIONS);
        for (size_t i = 0; i < n && st->anim_count < CSS_MAX_ANIMATIONS; i++) {
            const char *t[12]; size_t tl[12];
            size_t tn = split_ws_tokens(segs[i], slens[i], t, tl, 12);
            struct css_anim_spec sp;
            memset(&sp, 0, sizeof(sp));
            sp.iterations = 1.0f;
            sp.timing.kind = CSS_TIMING_EASE;
            int times = 0;
            for (size_t k = 0; k < tn; k++) {
                float sec = 0; struct css_timing tm; double num = 0;
                if (parse_time_sec(t[k], tl[k], &sec)) {
                    if (times == 0) sp.duration = sec > 0 ? sec : 0;
                    else if (times == 1) sp.delay = sec;
                    times++;
                } else if (parse_timing(t[k], tl[k], &tm)) {
                    sp.timing = tm;
                } else if (css_strcaseeq_n(t[k], tl[k], "infinite")) {
                    sp.iterations = -1.0f;
                } else if (css_strcaseeq_n(t[k], tl[k], "normal")) {
                    sp.direction = CSS_ADIR_NORMAL;
                } else if (css_strcaseeq_n(t[k], tl[k], "reverse")) {
                    sp.direction = CSS_ADIR_REVERSE;
                } else if (css_strcaseeq_n(t[k], tl[k], "alternate")) {
                    sp.direction = CSS_ADIR_ALT;
                } else if (css_strcaseeq_n(t[k], tl[k], "alternate-reverse")) {
                    sp.direction = CSS_ADIR_ALT_REV;
                } else if (css_strcaseeq_n(t[k], tl[k], "forwards")) {
                    sp.fill_mode = CSS_AFILL_FORWARDS;
                } else if (css_strcaseeq_n(t[k], tl[k], "backwards")) {
                    sp.fill_mode = CSS_AFILL_BACKWARDS;
                } else if (css_strcaseeq_n(t[k], tl[k], "both")) {
                    sp.fill_mode = CSS_AFILL_BOTH;
                } else if (css_strcaseeq_n(t[k], tl[k], "paused")) {
                    sp.paused = true;
                } else if (css_strcaseeq_n(t[k], tl[k], "running")) {
                    sp.paused = false;
                } else if (parse_number_or_pct(t[k], tl[k], 1.0, &num) && num >= 0) {
                    sp.iterations = (float)num;
                } else if (sp.name[0] == '\0' && !css_strcaseeq_n(t[k], tl[k], "none")) {
                    size_t cl = tl[k] < sizeof(sp.name) - 1 ? tl[k] : sizeof(sp.name) - 1;
                    memcpy(sp.name, t[k], cl); sp.name[cl] = '\0';
                }
            }
            if (sp.name[0] != '\0') st->anims[st->anim_count++] = sp;
        }
        break;
    }
    case CSS_PROP_ANIMATION_NAME: {
        st->anim_count = 0;
        if (css_strcaseeq_n(v, vlen, "none")) break;
        const char *segs[CSS_MAX_ANIMATIONS]; size_t slens[CSS_MAX_ANIMATIONS];
        size_t n = split_comma(v, vlen, segs, slens, CSS_MAX_ANIMATIONS);
        for (size_t i = 0; i < n; i++) {
            struct css_anim_spec *sp = &st->anims[st->anim_count++];
            memset(sp, 0, sizeof(*sp));
            sp->iterations = 1.0f;
            size_t cl = slens[i] < sizeof(sp->name) - 1 ? slens[i] : sizeof(sp->name) - 1;
            memcpy(sp->name, segs[i], cl); sp->name[cl] = '\0';
        }
        break;
    }
    case CSS_PROP_ANIMATION_DURATION: {
        const char *segs[CSS_MAX_ANIMATIONS]; size_t slens[CSS_MAX_ANIMATIONS];
        size_t n = split_comma(v, vlen, segs, slens, CSS_MAX_ANIMATIONS);
        for (size_t i = 0; i < st->anim_count && n > 0; i++)
            parse_time_sec(segs[i % n], slens[i % n], &st->anims[i].duration);
        break;
    }
    case CSS_PROP_ANIMATION_TIMING_FUNCTION: {
        const char *segs[CSS_MAX_ANIMATIONS]; size_t slens[CSS_MAX_ANIMATIONS];
        size_t n = split_comma(v, vlen, segs, slens, CSS_MAX_ANIMATIONS);
        for (size_t i = 0; i < st->anim_count && n > 0; i++)
            parse_timing(segs[i % n], slens[i % n], &st->anims[i].timing);
        break;
    }
    case CSS_PROP_ANIMATION_DELAY: {
        const char *segs[CSS_MAX_ANIMATIONS]; size_t slens[CSS_MAX_ANIMATIONS];
        size_t n = split_comma(v, vlen, segs, slens, CSS_MAX_ANIMATIONS);
        for (size_t i = 0; i < st->anim_count && n > 0; i++)
            parse_time_sec(segs[i % n], slens[i % n], &st->anims[i].delay);
        break;
    }
    case CSS_PROP_ANIMATION_ITERATION_COUNT: {
        const char *segs[CSS_MAX_ANIMATIONS]; size_t slens[CSS_MAX_ANIMATIONS];
        size_t n = split_comma(v, vlen, segs, slens, CSS_MAX_ANIMATIONS);
        for (size_t i = 0; i < st->anim_count && n > 0; i++) {
            if (css_strcaseeq_n(segs[i % n], slens[i % n], "infinite")) st->anims[i].iterations = -1.0f;
            else {
                double num = 1.0;
                if (parse_number_or_pct(segs[i % n], slens[i % n], 1.0, &num))
                    st->anims[i].iterations = (float)num;
            }
        }
        break;
    }
    case CSS_PROP_ANIMATION_DIRECTION: {
        const char *segs[CSS_MAX_ANIMATIONS]; size_t slens[CSS_MAX_ANIMATIONS];
        size_t n = split_comma(v, vlen, segs, slens, CSS_MAX_ANIMATIONS);
        for (size_t i = 0; i < st->anim_count && n > 0; i++) {
            if (css_strcaseeq_n(segs[i % n], slens[i % n], "reverse")) st->anims[i].direction = CSS_ADIR_REVERSE;
            else if (css_strcaseeq_n(segs[i % n], slens[i % n], "alternate")) st->anims[i].direction = CSS_ADIR_ALT;
            else if (css_strcaseeq_n(segs[i % n], slens[i % n], "alternate-reverse")) st->anims[i].direction = CSS_ADIR_ALT_REV;
            else st->anims[i].direction = CSS_ADIR_NORMAL;
        }
        break;
    }
    case CSS_PROP_ANIMATION_FILL_MODE: {
        const char *segs[CSS_MAX_ANIMATIONS]; size_t slens[CSS_MAX_ANIMATIONS];
        size_t n = split_comma(v, vlen, segs, slens, CSS_MAX_ANIMATIONS);
        for (size_t i = 0; i < st->anim_count && n > 0; i++) {
            if (css_strcaseeq_n(segs[i % n], slens[i % n], "forwards")) st->anims[i].fill_mode = CSS_AFILL_FORWARDS;
            else if (css_strcaseeq_n(segs[i % n], slens[i % n], "backwards")) st->anims[i].fill_mode = CSS_AFILL_BACKWARDS;
            else if (css_strcaseeq_n(segs[i % n], slens[i % n], "both")) st->anims[i].fill_mode = CSS_AFILL_BOTH;
            else st->anims[i].fill_mode = CSS_AFILL_NONE;
        }
        break;
    }
    case CSS_PROP_ANIMATION_PLAY_STATE: {
        const char *segs[CSS_MAX_ANIMATIONS]; size_t slens[CSS_MAX_ANIMATIONS];
        size_t n = split_comma(v, vlen, segs, slens, CSS_MAX_ANIMATIONS);
        for (size_t i = 0; i < st->anim_count && n > 0; i++)
            st->anims[i].paused = css_strcaseeq_n(segs[i % n], slens[i % n], "paused");
        break;
    }
    default:
        return false;
    }
    return true;
}
