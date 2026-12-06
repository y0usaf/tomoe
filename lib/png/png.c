#include "png.h"

#include <stdlib.h>
#include <string.h>

enum {
    MODE_IHDR = 0x01, MODE_PLTE = 0x02, MODE_IDAT = 0x04, MODE_AFTER_IDAT = 0x08,
    MODE_IEND = 0x10, MODE_ACTL = 0x20, MODE_FCTL = 0x40, MODE_COLOR = MODE_PLTE | MODE_IDAT,
    DIMENSION_LIMIT = 1000000, CHUNK_LIMIT = 8000000, MAX_PALETTE = 256, IDAT_CHUNK = 8192, LZMIN = 14,
};
#define CHUNK(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))
#define NO_MAX UINT32_MAX

enum png_color { COLOR_GRAY = 0, COLOR_RGB = 2, COLOR_PALETTE = 3, COLOR_GRAY_ALPHA = 4, COLOR_RGB_ALPHA = 6 };
enum png_kind { KIND_SKIP, KIND_IHDR, KIND_PLTE, KIND_IEND, KIND_TRNS, KIND_BKGD, KIND_ACTL };
enum png_output { OUT_ARGB32, OUT_RGB24, OUT_RGBA128F, OUT_RGB96F, OUT_RGBA8 };

struct png_rule { uint32_t name, longest, shortest; uint8_t before, after, multiple, kind; };

static const struct png_rule rules[] = {
    {CHUNK('I','H','D','R'), 13, 13, MODE_IHDR, 0, 0, KIND_IHDR}, {CHUNK('P','L','T','E'), NO_MAX, 0, 0, MODE_IHDR, 1, KIND_PLTE},
    {CHUNK('I','E','N','D'), NO_MAX, 0, 0, MODE_AFTER_IDAT, 0, KIND_IEND}, {CHUNK('t','R','N','S'), 256, 0, MODE_IDAT, MODE_IHDR, 0, KIND_TRNS},
    {CHUNK('c','H','R','M'), 32, 32, MODE_COLOR, MODE_IHDR, 0, KIND_SKIP}, {CHUNK('g','A','M','A'), 4, 4, MODE_COLOR, MODE_IHDR, 0, KIND_SKIP},
    {CHUNK('i','C','C','P'), CHUNK_LIMIT, LZMIN, MODE_COLOR, MODE_IHDR, 0, KIND_SKIP}, {CHUNK('s','B','I','T'), 4, 1, MODE_COLOR, MODE_IHDR, 0, KIND_SKIP},
    {CHUNK('s','R','G','B'), 1, 1, MODE_COLOR, MODE_IHDR, 0, KIND_SKIP}, {CHUNK('c','I','C','P'), 4, 4, MODE_COLOR, MODE_IHDR, 0, KIND_SKIP},
    {CHUNK('m','D','C','V'), 24, 24, MODE_COLOR, MODE_IHDR, 0, KIND_SKIP}, {CHUNK('e','X','I','f'), CHUNK_LIMIT, 4, 0, MODE_IHDR, 0, KIND_SKIP},
    {CHUNK('c','L','L','I'), 8, 8, MODE_COLOR, MODE_IHDR, 0, KIND_SKIP}, {CHUNK('t','E','X','t'), NO_MAX, 2, 0, MODE_IHDR, 1, KIND_SKIP},
    {CHUNK('z','T','X','t'), CHUNK_LIMIT, LZMIN, 0, MODE_IHDR, 1, KIND_SKIP}, {CHUNK('i','T','X','t'), NO_MAX, 6, 0, MODE_IHDR, 1, KIND_SKIP},
    {CHUNK('b','K','G','D'), 6, 1, MODE_IDAT, MODE_IHDR, 0, KIND_BKGD}, {CHUNK('h','I','S','T'), 1024, 0, MODE_PLTE, MODE_IHDR, 0, KIND_SKIP},
    {CHUNK('p','H','Y','s'), 9, 9, MODE_IDAT, MODE_IHDR, 0, KIND_SKIP}, {CHUNK('s','P','L','T'), NO_MAX, 3, MODE_IDAT, MODE_IHDR, 1, KIND_SKIP},
    {CHUNK('t','I','M','E'), 7, 7, 0, MODE_IHDR, 0, KIND_SKIP}, {CHUNK('o','F','F','s'), 9, 9, MODE_IDAT, MODE_IHDR, 0, KIND_SKIP},
    {CHUNK('p','C','A','L'), NO_MAX, 14, MODE_IDAT, MODE_IHDR, 0, KIND_SKIP}, {CHUNK('s','C','A','L'), CHUNK_LIMIT, 4, MODE_IDAT, MODE_IHDR, 0, KIND_SKIP},
    {CHUNK('a','c','T','L'), 8, 8, MODE_IDAT, MODE_IHDR, 0, KIND_ACTL},
};
#define RULE_COUNT (sizeof(rules) / sizeof(*rules))

static const uint16_t zl_len_base[29] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
static const uint8_t zl_len_extra[29] = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
static const uint16_t zl_dist_base[30] = {
    1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,
    1025,1537,2049,3073,4097,6145,8193,12289,16385,24577
};
static const uint8_t zl_dist_extra[30] = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };
static const uint8_t zl_bl_extra[19] = { 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,3,7 };
static const uint8_t zl_bl_order[19] = { 16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15 };

static inline uint32_t be32(const unsigned char *b) { return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3]; }
static inline uint32_t be16(const unsigned char *b) { return (uint32_t)b[0] << 8 | b[1]; }
static inline void put32(unsigned char *b, uint32_t v) { b[0] = (unsigned char)(v >> 24); b[1] = (unsigned char)(v >> 16); b[2] = (unsigned char)(v >> 8); b[3] = (unsigned char)v; }
static inline unsigned bit_reverse(unsigned code, unsigned len) {
    unsigned res = 0; do { res = (res << 1) | (code & 1u); code >>= 1; } while (--len); return res;
}
static const uint32_t crc32_tbl[256] = {
    0x00000000u,0x77073096u,0xee0e612cu,0x990951bau,0x076dc419u,0x706af48fu,0xe963a535u,0x9e6495a3u,0x0edb8832u,0x79dcb8a4u,0xe0d5e91eu,0x97d2d988u,0x09b64c2bu,0x7eb17cbdu,0xe7b82d07u,0x90bf1d91u,
    0x1db71064u,0x6ab020f2u,0xf3b97148u,0x84be41deu,0x1adad47du,0x6ddde4ebu,0xf4d4b551u,0x83d385c7u,0x136c9856u,0x646ba8c0u,0xfd62f97au,0x8a65c9ecu,0x14015c4fu,0x63066cd9u,0xfa0f3d63u,0x8d080df5u,
    0x3b6e20c8u,0x4c69105eu,0xd56041e4u,0xa2677172u,0x3c03e4d1u,0x4b04d447u,0xd20d85fdu,0xa50ab56bu,0x35b5a8fau,0x42b2986cu,0xdbbbc9d6u,0xacbcf940u,0x32d86ce3u,0x45df5c75u,0xdcd60dcfu,0xabd13d59u,
    0x26d930acu,0x51de003au,0xc8d75180u,0xbfd06116u,0x21b4f4b5u,0x56b3c423u,0xcfba9599u,0xb8bda50fu,0x2802b89eu,0x5f058808u,0xc60cd9b2u,0xb10be924u,0x2f6f7c87u,0x58684c11u,0xc1611dabu,0xb6662d3du,
    0x76dc4190u,0x01db7106u,0x98d220bcu,0xefd5102au,0x71b18589u,0x06b6b51fu,0x9fbfe4a5u,0xe8b8d433u,0x7807c9a2u,0x0f00f934u,0x9609a88eu,0xe10e9818u,0x7f6a0dbbu,0x086d3d2du,0x91646c97u,0xe6635c01u,
    0x6b6b51f4u,0x1c6c6162u,0x856530d8u,0xf262004eu,0x6c0695edu,0x1b01a57bu,0x8208f4c1u,0xf50fc457u,0x65b0d9c6u,0x12b7e950u,0x8bbeb8eau,0xfcb9887cu,0x62dd1ddfu,0x15da2d49u,0x8cd37cf3u,0xfbd44c65u,
    0x4db26158u,0x3ab551ceu,0xa3bc0074u,0xd4bb30e2u,0x4adfa541u,0x3dd895d7u,0xa4d1c46du,0xd3d6f4fbu,0x4369e96au,0x346ed9fcu,0xad678846u,0xda60b8d0u,0x44042d73u,0x33031de5u,0xaa0a4c5fu,0xdd0d7cc9u,
    0x5005713cu,0x270241aau,0xbe0b1010u,0xc90c2086u,0x5768b525u,0x206f85b3u,0xb966d409u,0xce61e49fu,0x5edef90eu,0x29d9c998u,0xb0d09822u,0xc7d7a8b4u,0x59b33d17u,0x2eb40d81u,0xb7bd5c3bu,0xc0ba6cadu,
    0xedb88320u,0x9abfb3b6u,0x03b6e20cu,0x74b1d29au,0xead54739u,0x9dd277afu,0x04db2615u,0x73dc1683u,0xe3630b12u,0x94643b84u,0x0d6d6a3eu,0x7a6a5aa8u,0xe40ecf0bu,0x9309ff9du,0x0a00ae27u,0x7d079eb1u,
    0xf00f9344u,0x8708a3d2u,0x1e01f268u,0x6906c2feu,0xf762575du,0x806567cbu,0x196c3671u,0x6e6b06e7u,0xfed41b76u,0x89d32be0u,0x10da7a5au,0x67dd4accu,0xf9b9df6fu,0x8ebeeff9u,0x17b7be43u,0x60b08ed5u,
    0xd6d6a3e8u,0xa1d1937eu,0x38d8c2c4u,0x4fdff252u,0xd1bb67f1u,0xa6bc5767u,0x3fb506ddu,0x48b2364bu,0xd80d2bdau,0xaf0a1b4cu,0x36034af6u,0x41047a60u,0xdf60efc3u,0xa867df55u,0x316e8eefu,0x4669be79u,
    0xcb61b38cu,0xbc66831au,0x256fd2a0u,0x5268e236u,0xcc0c7795u,0xbb0b4703u,0x220216b9u,0x5505262fu,0xc5ba3bbeu,0xb2bd0b28u,0x2bb45a92u,0x5cb36a04u,0xc2d7ffa7u,0xb5d0cf31u,0x2cd99e8bu,0x5bdeae1du,
    0x9b64c2b0u,0xec63f226u,0x756aa39cu,0x026d930au,0x9c0906a9u,0xeb0e363fu,0x72076785u,0x05005713u,0x95bf4a82u,0xe2b87a14u,0x7bb12baeu,0x0cb61b38u,0x92d28e9bu,0xe5d5be0du,0x7cdcefb7u,0x0bdbdf21u,
    0x86d3d2d4u,0xf1d4e242u,0x68ddb3f8u,0x1fda836eu,0x81be16cdu,0xf6b9265bu,0x6fb077e1u,0x18b74777u,0x88085ae6u,0xff0f6a70u,0x66063bcau,0x11010b5cu,0x8f659effu,0xf862ae69u,0x616bffd3u,0x166ccf45u,
    0xa00ae278u,0xd70dd2eeu,0x4e048354u,0x3903b3c2u,0xa7672661u,0xd06016f7u,0x4969474du,0x3e6e77dbu,0xaed16a4au,0xd9d65adcu,0x40df0b66u,0x37d83bf0u,0xa9bcae53u,0xdebb9ec5u,0x47b2cf7fu,0x30b5ffe9u,
    0xbdbdf21cu,0xcabac28au,0x53b39330u,0x24b4a3a6u,0xbad03605u,0xcdd70693u,0x54de5729u,0x23d967bfu,0xb3667a2eu,0xc4614ab8u,0x5d681b02u,0x2a6f2b94u,0xb40bbe37u,0xc30c8ea1u,0x5a05df1bu,0x2d02ef8du,
};

uint32_t tomoe_png_crc32(uint32_t crc, const unsigned char *data, size_t len) {
    if (!data) return 0;
    crc = ~crc;
    for (size_t i = 0; i < len; i++) crc = (crc >> 8) ^ crc32_tbl[(crc ^ data[i]) & 0xffu];
    return ~crc;
}
static uint32_t png_adler32(uint32_t adler, const unsigned char *data, size_t len) {
    uint32_t s1 = adler & 0xffffu, s2 = (adler >> 16) & 0xffffu;
    while (len) {
        size_t chunk = len > 5552 ? 5552 : len; len -= chunk;
        while (chunk--) { s1 += *data++; s2 += s1; }
        s1 %= 65521u; s2 %= 65521u;
    }
    return (s2 << 16) | s1;
}

enum { INF_RES_OK = 0, INF_RES_END = 1, INF_RES_BAD = -1, INF_FAST_BITS = 9, INF_FAST_MASK = (1 << INF_FAST_BITS) - 1 };
enum inf_state {
    INF_HEAD, INF_BLOCK, INF_STORED_LEN, INF_STORED_COPY, INF_DYN_HDR, INF_DYN_CODELEN,
    INF_DYN_LENS, INF_DYN_REP, INF_LITLEN, INF_MATCH_LEN, INF_DIST_SYM, INF_MATCH_DIST,
    INF_MATCH_COPY, INF_TRAILER, INF_DONE, INF_BAD
};
enum huff_kind { HUFF_CODES, HUFF_LENS, HUFF_DISTS };

struct png_huff { uint16_t count[16], offs[16], symbols[288], fast[1 << INF_FAST_BITS]; int max_len; };
struct png_inflate {
    enum inf_state state;
    uint64_t bitbuf;
    unsigned bitcnt, bfinal, wsize, wpos, whave, copy_len, copy_dist, len_sym, dist_sym;
    unsigned nlen, ndist, ncode, dyn_idx, dyn_sym;
    int raw;
    uint32_t adler;
    unsigned char code_lens[19], sym_lens[288 + 32], window[32768];
    struct png_huff code_huff, lit_huff, dist_huff;
};

static inline int fill_bits(struct png_inflate *s, unsigned need, const unsigned char **in, size_t *avail) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    if (s->bitcnt < need && *avail >= 8) {
        uint64_t word; memcpy(&word, *in, 8);
        unsigned take = (63u - s->bitcnt) >> 3;
        s->bitbuf |= word << s->bitcnt; s->bitcnt += take << 3;
        s->bitbuf &= (1ull << s->bitcnt) - 1ull; *in += take; *avail -= take;
        return s->bitcnt >= need;
    }
#endif
    while (s->bitcnt < need) {
        if (!*avail) return 0;
        s->bitbuf |= (uint64_t)(*(*in)++) << s->bitcnt; s->bitcnt += 8; (*avail)--;
    }
    return 1;
}
static inline unsigned take_bits(struct png_inflate *s, unsigned n) {
    unsigned v = (unsigned)(s->bitbuf & ((1ull << n) - 1ull)); s->bitbuf >>= n; s->bitcnt -= n; return v;
}
static inline void align_bits(struct png_inflate *s) { unsigned drop = s->bitcnt & 7u; s->bitbuf >>= drop; s->bitcnt -= drop; }

static int huff_build(struct png_huff *h, const unsigned char *lens, unsigned count, enum huff_kind kind) {
    memset(h->count, 0, sizeof(h->count));
    memset(h->fast, 0, sizeof(h->fast));
    h->max_len = 0;
    for (unsigned i = 0; i < count; i++) if (lens[i]) {
        if (lens[i] > 15) return -1;
        h->count[lens[i]]++; if (lens[i] > h->max_len) h->max_len = lens[i];
    }
    if (!h->max_len) { h->max_len = 1; return 0; }
    int left = 1;
    for (int len = 1; len <= 15; len++) { left = (left << 1) - h->count[len]; if (left < 0) return -1; }
    if (left > 0 && (kind == HUFF_CODES || (h->max_len > 1 && !(count - h->count[0] == 1 && h->count[1] == 1)))) return -1;
    unsigned off = 0;
    for (int len = 1; len <= 15; len++) { h->offs[len] = (uint16_t)off; off += h->count[len]; }
    uint16_t next[16]; memcpy(next, h->offs, sizeof(next));
    for (unsigned i = 0; i < count; i++) if (lens[i]) h->symbols[next[lens[i]]++] = (uint16_t)i;
    unsigned code = 0, idx = 0;
    for (int len = 1; len <= INF_FAST_BITS; len++) {
        for (unsigned k = 0; k < h->count[len]; k++) {
            unsigned rev = bit_reverse(code++, (unsigned)len);
            uint16_t entry = (uint16_t)((h->symbols[idx++] << 4) | (unsigned)len);
            for (unsigned fill = rev; fill < (1u << INF_FAST_BITS); fill += 1u << len) h->fast[fill] = entry;
        }
        code <<= 1;
    }
    return 0;
}
static inline int huff_decode(struct png_inflate *s, const struct png_huff *h, const unsigned char **in, size_t *avail) {
    if (s->bitcnt < INF_FAST_BITS) fill_bits(s, INF_FAST_BITS, in, avail);
    uint16_t entry = h->fast[s->bitbuf & INF_FAST_MASK];
    if (entry && (unsigned)(entry & 0xfu) <= s->bitcnt) {
        unsigned len = entry & 0xfu; s->bitbuf >>= len; s->bitcnt -= len; return entry >> 4;
    }
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= h->max_len; len++) {
        if (s->bitcnt < (unsigned)len && !fill_bits(s, (unsigned)len, in, avail)) return -1;
        code = (code << 1) | (int)((s->bitbuf >> (len - 1)) & 1u);
        int cnt = h->count[len];
        if (code - cnt < first) {
            s->bitbuf >>= len; s->bitcnt -= (unsigned)len; return h->symbols[index + (code - first)];
        }
        index += cnt; first = (first + cnt) << 1;
    }
    return -2;
}
static void huff_build_fixed(struct png_huff *lit, struct png_huff *dist) {
    unsigned char l[288];
    memset(l, 8, 144); memset(l + 144, 9, 112); memset(l + 256, 7, 24); memset(l + 280, 8, 8);
    huff_build(lit, l, 288, HUFF_LENS);
    memset(l, 5, 32); huff_build(dist, l, 32, HUFF_DISTS);
}
static inline void inf_win_put(struct png_inflate *s, const unsigned char *src, size_t n) {
    unsigned wsize = s->wsize, wpos = s->wpos;
    if (n >= wsize) { memcpy(s->window, src + (n - wsize), wsize); s->wpos = 0; s->whave = wsize; return; }
    size_t first = wsize - wpos;
    if (n <= first) { memcpy(s->window + wpos, src, n); wpos = (wpos + (unsigned)n) & (wsize - 1u); }
    else { memcpy(s->window + wpos, src, first); memcpy(s->window, src + first, n - first); wpos = (unsigned)(n - first); }
    s->wpos = wpos;
    if (s->whave < wsize) { size_t add = wsize - s->whave; s->whave += (unsigned)(n < add ? n : add); }
}
static int png_inflate_step(struct png_inflate *s, const unsigned char **in_ptr,
        size_t *in_avail_ptr, unsigned char **out_ptr, size_t *out_avail_ptr) {
    const unsigned char *in = *in_ptr;
    size_t in_avail = *in_avail_ptr, out_avail = *out_avail_ptr;
    unsigned char *out = *out_ptr, *out_start = out;
    int status = INF_RES_OK;
    for (;;) {
        if (s->state == INF_DONE) { status = INF_RES_END; break; }
        if (s->state == INF_BAD) { status = INF_RES_BAD; break; }
        switch (s->state) {
        case INF_HEAD: {
            if (!fill_bits(s, 16, &in, &in_avail)) goto pause;
            unsigned cmf = take_bits(s, 8), flg = take_bits(s, 8);
            if ((cmf & 0x0fu) != 8u || (cmf >> 4) > 7u || ((cmf << 8) + flg) % 31u || (flg & 0x20u)) { s->state = INF_BAD; break; }
            s->wsize = 1u << ((cmf >> 4) + 8u); s->state = INF_BLOCK; break;
        }
        case INF_BLOCK:
            if (!fill_bits(s, 3, &in, &in_avail)) goto pause;
            s->bfinal = take_bits(s, 1);
            switch (take_bits(s, 2)) {
            case 0: align_bits(s); s->state = INF_STORED_LEN; break;
            case 1: huff_build_fixed(&s->lit_huff, &s->dist_huff); s->state = INF_LITLEN; break;
            case 2: s->state = INF_DYN_HDR; break;
            default: s->state = INF_BAD;
            }
            break;
        case INF_STORED_LEN: {
            if (!fill_bits(s, 32, &in, &in_avail)) goto pause;
            unsigned len = take_bits(s, 16), nlen = take_bits(s, 16);
            if ((len ^ 0xffffu) != nlen) { s->state = INF_BAD; break; }
            s->copy_len = len;
            s->state = len ? INF_STORED_COPY : (s->bfinal ? INF_TRAILER : INF_BLOCK); break;
        }
        case INF_STORED_COPY:
            if (!out_avail) goto pause;
            while (s->copy_len && out_avail && s->bitcnt >= 8) {
                unsigned char b = (unsigned char)take_bits(s, 8);
                *out++ = b; out_avail--; s->copy_len--;
                s->window[s->wpos] = b; s->wpos = (s->wpos + 1u) & (s->wsize - 1u);
                if (s->whave < s->wsize) s->whave++;
            }
            if (s->copy_len && out_avail) {
                size_t take = s->copy_len;
                if (take > in_avail) take = in_avail;
                if (take > out_avail) take = out_avail;
                if (!take) goto pause;
                memcpy(out, in, take); inf_win_put(s, in, take);
                in += take; in_avail -= take; out += take; out_avail -= take; s->copy_len -= (unsigned)take;
            }
            if (!s->copy_len) s->state = s->bfinal ? INF_TRAILER : INF_BLOCK;
            else if (!out_avail) goto pause;
            break;
        case INF_DYN_HDR:
            if (!fill_bits(s, 14, &in, &in_avail)) goto pause;
            s->nlen = take_bits(s, 5) + 257u; s->ndist = take_bits(s, 5) + 1u; s->ncode = take_bits(s, 4) + 4u;
            if (s->nlen > 286u || s->ndist > 30u) { s->state = INF_BAD; break; }
            memset(s->code_lens, 0, sizeof(s->code_lens)); s->dyn_idx = 0; s->state = INF_DYN_CODELEN; break;
        case INF_DYN_CODELEN:
            while (s->dyn_idx < s->ncode) {
                if (!fill_bits(s, 3, &in, &in_avail)) goto pause;
                s->code_lens[zl_bl_order[s->dyn_idx++]] = (unsigned char)take_bits(s, 3);
            }
            if (huff_build(&s->code_huff, s->code_lens, 19, HUFF_CODES)) { s->state = INF_BAD; break; }
            s->dyn_idx = 0; s->state = INF_DYN_LENS; break;
        case INF_DYN_LENS:
            while (s->dyn_idx < s->nlen + s->ndist) {
                int sym = huff_decode(s, &s->code_huff, &in, &in_avail);
                if (sym == -1) goto pause;
                if (sym < 0) { s->state = INF_BAD; break; }
                if (sym < 16) s->sym_lens[s->dyn_idx++] = (unsigned char)sym;
                else { s->dyn_sym = (unsigned)sym; s->state = INF_DYN_REP; break; }
            }
            if (s->state != INF_DYN_LENS) break;
            if (!s->sym_lens[256] || huff_build(&s->lit_huff, s->sym_lens, s->nlen, HUFF_LENS) ||
                    huff_build(&s->dist_huff, s->sym_lens + s->nlen, s->ndist, HUFF_DISTS))
                s->state = INF_BAD;
            else s->state = INF_LITLEN;
            break;
        case INF_DYN_REP: {
            unsigned need = s->dyn_sym == 16 ? 2u : s->dyn_sym == 17 ? 3u : 7u;
            unsigned base = s->dyn_sym == 18 ? 11u : 3u;
            if (!fill_bits(s, need, &in, &in_avail)) goto pause;
            unsigned count = base + take_bits(s, need);
            unsigned char val = 0;
            if (s->dyn_sym == 16) { if (!s->dyn_idx) { s->state = INF_BAD; break; } val = s->sym_lens[s->dyn_idx - 1]; }
            if (s->dyn_idx + count > s->nlen + s->ndist) { s->state = INF_BAD; break; }
            memset(s->sym_lens + s->dyn_idx, val, count); s->dyn_idx += count; s->state = INF_DYN_LENS; break;
        }
        case INF_LITLEN:
            for (;;) {
                if (!out_avail) goto pause;
                int sym = huff_decode(s, &s->lit_huff, &in, &in_avail);
                if (sym == -1) goto pause;
                if (sym < 0) { s->state = INF_BAD; break; }
                if (sym < 256) {
                    *out++ = (unsigned char)sym; out_avail--;
                    s->window[s->wpos] = (unsigned char)sym; s->wpos = (s->wpos + 1u) & (s->wsize - 1u);
                    if (s->whave < s->wsize) s->whave++;
                } else if (sym == 256) { s->state = s->bfinal ? INF_TRAILER : INF_BLOCK; break; }
                else if (sym <= 285) { s->len_sym = (unsigned)(sym - 257); s->state = INF_MATCH_LEN; break; }
                else { s->state = INF_BAD; break; }
            }
            break;
        case INF_MATCH_LEN: {
            unsigned eb = zl_len_extra[s->len_sym];
            if (eb && !fill_bits(s, eb, &in, &in_avail)) goto pause;
            s->copy_len = zl_len_base[s->len_sym] + (eb ? take_bits(s, eb) : 0u);
            s->state = INF_DIST_SYM; break;
        }
        case INF_DIST_SYM: {
            int sym = huff_decode(s, &s->dist_huff, &in, &in_avail);
            if (sym == -1) goto pause;
            if (sym < 0 || sym >= 30) { s->state = INF_BAD; break; }
            s->dist_sym = (unsigned)sym; s->state = INF_MATCH_DIST; break;
        }
        case INF_MATCH_DIST: {
            unsigned eb = zl_dist_extra[s->dist_sym];
            if (eb && !fill_bits(s, eb, &in, &in_avail)) goto pause;
            s->copy_dist = zl_dist_base[s->dist_sym] + (eb ? take_bits(s, eb) : 0u);
            s->state = (!s->copy_dist || s->copy_dist > s->whave || s->copy_dist > s->wsize) ? INF_BAD : INF_MATCH_COPY;
            break;
        }
        case INF_MATCH_COPY: {
            if (!out_avail) goto pause;
            unsigned mask = s->wsize - 1u, dist = s->copy_dist;
            unsigned n = s->copy_len < out_avail ? s->copy_len : (unsigned)out_avail;
            if (dist == 1) { memset(out, s->window[(s->wpos - 1u) & mask], n); inf_win_put(s, out, n); out += n; }
            else if (dist >= n) {
                unsigned src = (s->wpos - dist) & mask, first = s->wsize - src;
                if (n <= first) memcpy(out, s->window + src, n);
                else { memcpy(out, s->window + src, first); memcpy(out + first, s->window, n - first); }
                inf_win_put(s, out, n); out += n;
            } else {
                unsigned wpos = s->wpos, whave = s->whave, wsize = s->wsize;
                for (unsigned i = 0; i < n; i++) {
                    unsigned char b = s->window[(wpos - dist) & mask];
                    s->window[wpos] = b; wpos = (wpos + 1u) & mask; if (whave < wsize) whave++;
                    *out++ = b;
                }
                s->wpos = wpos; s->whave = whave;
            }
            out_avail -= n; s->copy_len -= n;
            if (!s->copy_len) s->state = INF_LITLEN; else goto pause;
            break;
        }
        case INF_TRAILER:
            if (s->raw) { s->state = INF_DONE; break; }
            if (out > out_start) { s->adler = png_adler32(s->adler, out_start, (size_t)(out - out_start)); out_start = out; }
            align_bits(s);
            if (!fill_bits(s, 32, &in, &in_avail)) goto pause;
            {
                uint32_t b0 = take_bits(s, 8), b1 = take_bits(s, 8), b2 = take_bits(s, 8), b3 = take_bits(s, 8);
                s->state = (b0 << 24 | b1 << 16 | b2 << 8 | b3) == s->adler ? INF_DONE : INF_BAD;
            }
            break;
        case INF_DONE: case INF_BAD: break;
        }
    }
pause:
    if (!s->raw && out > out_start) s->adler = png_adler32(s->adler, out_start, (size_t)(out - out_start));
    *in_ptr = in; *in_avail_ptr = in_avail; *out_ptr = out; *out_avail_ptr = out_avail;
    return status;
}
static enum png_status png_inflate_run(const unsigned char *in, size_t in_len,
        unsigned char **out, size_t *out_len, int raw, size_t limit) {
    struct png_inflate *s = calloc(1, sizeof(*s));
    size_t cap = in_len < 1024 ? 4096 : in_len * 4;
    if (limit && cap > limit) cap = limit;
    unsigned char *buf = malloc(cap);
    size_t len = 0, in_rem = in_len;
    const unsigned char *in_cur = in;
    enum png_status err = PNG_HARD;
    if (!s || !buf) goto fail;
    s->adler = 1; s->state = raw ? INF_BLOCK : INF_HEAD; s->raw = raw;
    if (raw) s->wsize = 32768;
    for (;;) {
        unsigned char *out_cur = buf + len; size_t out_rem = cap - len;
        int res = png_inflate_step(s, &in_cur, &in_rem, &out_cur, &out_rem);
        len = (size_t)(out_cur - buf);
        if (res == INF_RES_END) { free(s); *out = buf; *out_len = len; return PNG_OK; }
        if (res != INF_RES_OK || out_rem) { err = PNG_BAD; goto fail; }
        if (limit && len >= limit) goto fail;
        size_t ncap = cap * 2;
        if (ncap < cap) goto fail;
        if (limit && ncap > limit) ncap = limit;
        unsigned char *grown = realloc(buf, ncap);
        if (!grown) goto fail;
        buf = grown; cap = ncap;
    }
fail:
    free(s); free(buf); return err;
}
enum png_status tomoe_png_inflate(const unsigned char *in, size_t in_len, unsigned char **out, size_t *out_len) {
    return png_inflate_run(in, in_len, out, out_len, 0, 0);
}
enum png_status tomoe_png_inflate_raw(const unsigned char *in, size_t in_len, unsigned char **out, size_t *out_len) {
    return png_inflate_run(in, in_len, out, out_len, 1, 0);
}
enum png_status tomoe_png_inflate_raw_limit(const unsigned char *in, size_t in_len, unsigned char **out, size_t *out_len, size_t limit) {
    return png_inflate_run(in, in_len, out, out_len, 1, limit);
}

enum {
    DEF_MIN_MATCH = 3, DEF_MAX_MATCH = 258, DEF_MIN_LOOKAHEAD = 262, DEF_LENGTH_CODES = 29,
    DEF_LITERALS = 256, DEF_L_CODES = 286, DEF_D_CODES = 30, DEF_BL_CODES = 19,
    DEF_HEAP_SIZE = 573, DEF_MAX_BITS = 15, DEF_MAX_BL_BITS = 7, DEF_END_BLOCK = 256,
    DEF_LIT_BUFSIZE = 16384, DEF_HASH_SIZE = 32768, DEF_HASH_MASK = 32767, DEF_HASH_SHIFT = 5, DEF_TOO_FAR = 4096,
};

struct def_ct { union { uint16_t freq, code; } fc; union { uint16_t dad, len; } dl; };
struct def_static_desc { const struct def_ct *static_tree; const uint8_t *extra_bits; int extra_base, elems, max_length; };
struct def_tree_desc { struct def_ct *dyn_tree; int max_code; const struct def_static_desc *stat_desc; };

struct png_deflate {
    const unsigned char *in;
    size_t in_len, in_pos, out_len, out_cap, window_size;
    unsigned char *out, *window, *pending_buf, *sym_buf;
    unsigned w_bits, w_size, w_mask, ins_h, strstart, match_start, lookahead, insert;
    unsigned match_length, prev_length, prev_match, sym_next, sym_end, pending;
    int match_available, filtered, heap_len, heap_max, bi_valid;
    long block_start;
    uint16_t *prev, *head, bi_buf, bl_count[DEF_MAX_BITS + 1];
    uint32_t adler;
    unsigned long opt_len, static_len;
    int heap[DEF_HEAP_SIZE];
    unsigned char depth[DEF_HEAP_SIZE], length_code[256], dist_code[512];
    struct def_ct dyn_ltree[DEF_HEAP_SIZE], dyn_dtree[2 * DEF_D_CODES + 1], bl_tree[2 * DEF_BL_CODES + 1];
    struct def_ct static_ltree[DEF_L_CODES + 2], static_dtree[DEF_D_CODES];
    struct def_static_desc static_l_desc, static_d_desc, static_bl_desc;
    struct def_tree_desc l_desc, d_desc, bl_desc;
};

static inline void def_put_byte(struct png_deflate *s, unsigned char c) { s->pending_buf[s->pending++] = c; }
static inline void def_put_short(struct png_deflate *s, uint16_t w) { def_put_byte(s, (unsigned char)w); def_put_byte(s, (unsigned char)(w >> 8)); }
static inline void def_put_short_msb(struct png_deflate *s, uint16_t w) { def_put_byte(s, (unsigned char)(w >> 8)); def_put_byte(s, (unsigned char)w); }
static inline void def_send_bits(struct png_deflate *s, int val, int len) {
    if (s->bi_valid > 16 - len) {
        s->bi_buf = (uint16_t)(s->bi_buf | ((unsigned)val << s->bi_valid));
        def_put_short(s, s->bi_buf);
        s->bi_buf = (uint16_t)((unsigned)val >> (16 - s->bi_valid));
        s->bi_valid += len - 16;
    } else { s->bi_buf = (uint16_t)(s->bi_buf | ((unsigned)val << s->bi_valid)); s->bi_valid += len; }
}
static void def_bi_windup(struct png_deflate *s) {
    if (s->bi_valid > 8) def_put_short(s, s->bi_buf);
    else if (s->bi_valid > 0) def_put_byte(s, (unsigned char)s->bi_buf);
    s->bi_buf = 0; s->bi_valid = 0;
}
static void def_gen_codes(struct def_ct *tree, int max_code, const uint16_t *bl_count) {
    uint16_t next[DEF_MAX_BITS + 1]; unsigned code = 0;
    for (int bits = 1; bits <= DEF_MAX_BITS; bits++) next[bits] = (uint16_t)(code = (code + bl_count[bits - 1]) << 1);
    for (int n = 0; n <= max_code; n++)
        if (tree[n].dl.len) tree[n].fc.code = (uint16_t)bit_reverse(next[tree[n].dl.len]++, tree[n].dl.len);
}
static void def_init_block(struct png_deflate *s) {
    for (int n = 0; n < DEF_L_CODES; n++) s->dyn_ltree[n].fc.freq = 0;
    for (int n = 0; n < DEF_D_CODES; n++) s->dyn_dtree[n].fc.freq = 0;
    for (int n = 0; n < DEF_BL_CODES; n++) s->bl_tree[n].fc.freq = 0;
    s->dyn_ltree[DEF_END_BLOCK].fc.freq = 1; s->opt_len = s->static_len = 0; s->sym_next = 0;
}
static void def_tr_init(struct png_deflate *s) {
    uint16_t bl_count[DEF_MAX_BITS + 1] = {0}; int length = 0, dist = 0, code;
    for (code = 0; code < DEF_LENGTH_CODES - 1; code++)
        for (int n = 0; n < (1 << zl_len_extra[code]); n++) s->length_code[length++] = (unsigned char)code;
    s->length_code[length - 1] = (unsigned char)code;
    for (code = 0; code < 16; code++)
        for (int n = 0; n < (1 << zl_dist_extra[code]); n++) s->dist_code[dist++] = (unsigned char)code;
    dist >>= 7;
    for (; code < DEF_D_CODES; code++)
        for (int n = 0; n < (1 << (zl_dist_extra[code] - 7)); n++) s->dist_code[256 + dist++] = (unsigned char)code;
    for (int n = 0; n < 288; n++) {
        unsigned l = n <= 143 ? 8u : n <= 255 ? 9u : n <= 279 ? 7u : 8u;
        s->static_ltree[n].dl.len = (uint16_t)l; bl_count[l]++;
    }
    def_gen_codes(s->static_ltree, DEF_L_CODES + 1, bl_count);
    for (int n = 0; n < DEF_D_CODES; n++) { s->static_dtree[n].dl.len = 5; s->static_dtree[n].fc.code = (uint16_t)bit_reverse((unsigned)n, 5); }
    s->static_l_desc = (struct def_static_desc){ s->static_ltree, zl_len_extra, DEF_LITERALS + 1, DEF_L_CODES, DEF_MAX_BITS };
    s->static_d_desc = (struct def_static_desc){ s->static_dtree, zl_dist_extra, 0, DEF_D_CODES, DEF_MAX_BITS };
    s->static_bl_desc = (struct def_static_desc){ NULL, zl_bl_extra, 0, DEF_BL_CODES, DEF_MAX_BL_BITS };
    s->l_desc = (struct def_tree_desc){ s->dyn_ltree, 0, &s->static_l_desc };
    s->d_desc = (struct def_tree_desc){ s->dyn_dtree, 0, &s->static_d_desc };
    s->bl_desc = (struct def_tree_desc){ s->bl_tree, 0, &s->static_bl_desc };
    def_init_block(s);
}
static inline int def_smaller(const struct def_ct *t, int n, int m, const unsigned char *d) {
    return t[n].fc.freq < t[m].fc.freq || (t[n].fc.freq == t[m].fc.freq && d[n] <= d[m]);
}
static void def_pqdownheap(struct png_deflate *s, const struct def_ct *tree, int k) {
    int v = s->heap[k], j = k << 1;
    while (j <= s->heap_len) {
        if (j < s->heap_len && def_smaller(tree, s->heap[j + 1], s->heap[j], s->depth)) j++;
        if (def_smaller(tree, v, s->heap[j], s->depth)) break;
        s->heap[k] = s->heap[j]; k = j; j <<= 1;
    }
    s->heap[k] = v;
}
static void def_build_tree(struct png_deflate *s, struct def_tree_desc *desc) {
    struct def_ct *tree = desc->dyn_tree;
    const struct def_ct *stree = desc->stat_desc->static_tree;
    const uint8_t *extra = desc->stat_desc->extra_bits;
    int base = desc->stat_desc->extra_base, elems = desc->stat_desc->elems, max_len = desc->stat_desc->max_length, max_code = -1;
    s->heap_len = 0; s->heap_max = DEF_HEAP_SIZE;
    for (int n = 0; n < elems; n++)
        if (tree[n].fc.freq) { s->heap[++s->heap_len] = max_code = n; s->depth[n] = 0; } else tree[n].dl.len = 0;
    while (s->heap_len < 2) {
        int node = s->heap[++s->heap_len] = (max_code < 2 ? ++max_code : 0);
        tree[node].fc.freq = 1; s->depth[node] = 0; s->opt_len--;
        if (stree) s->static_len -= stree[node].dl.len;
    }
    desc->max_code = max_code;
    for (int n = s->heap_len / 2; n >= 1; n--) def_pqdownheap(s, tree, n);
    int node = elems;
    do {
        int n = s->heap[1]; s->heap[1] = s->heap[s->heap_len--]; def_pqdownheap(s, tree, 1);
        int m = s->heap[1]; s->heap[--s->heap_max] = n; s->heap[--s->heap_max] = m;
        tree[node].fc.freq = (uint16_t)(tree[n].fc.freq + tree[m].fc.freq);
        s->depth[node] = (unsigned char)((s->depth[n] >= s->depth[m] ? s->depth[n] : s->depth[m]) + 1);
        tree[n].dl.dad = tree[m].dl.dad = (uint16_t)node;
        s->heap[1] = node++; def_pqdownheap(s, tree, 1);
    } while (s->heap_len >= 2);
    s->heap[--s->heap_max] = s->heap[1];
    memset(s->bl_count, 0, sizeof(s->bl_count));
    tree[s->heap[s->heap_max]].dl.len = 0;
    int overflow = 0, h;
    for (h = s->heap_max + 1; h < DEF_HEAP_SIZE; h++) {
        int n = s->heap[h], bits = tree[tree[n].dl.dad].dl.len + 1;
        if (bits > max_len) { bits = max_len; overflow++; }
        tree[n].dl.len = (uint16_t)bits;
        if (n > max_code) continue;
        s->bl_count[bits]++;
        int xbits = n >= base ? extra[n - base] : 0;
        uint16_t f = tree[n].fc.freq;
        s->opt_len += (unsigned long)f * (unsigned)(bits + xbits);
        if (stree) s->static_len += (unsigned long)f * (unsigned)(stree[n].dl.len + xbits);
    }
    if (overflow) {
        do {
            int bits = max_len - 1; while (!s->bl_count[bits]) bits--;
            s->bl_count[bits]--; s->bl_count[bits + 1] += 2; s->bl_count[max_len]--; overflow -= 2;
        } while (overflow > 0);
        for (int bits = max_len; bits; bits--)
            for (int n = s->bl_count[bits]; n; ) {
                int m = s->heap[--h]; if (m > max_code) continue;
                if ((unsigned)tree[m].dl.len != (unsigned)bits) {
                    s->opt_len += ((unsigned long)bits - tree[m].dl.len) * tree[m].fc.freq;
                    tree[m].dl.len = (uint16_t)bits;
                }
                n--;
            }
    }
    def_gen_codes(tree, max_code, s->bl_count);
}
static void def_walk_tree(struct png_deflate *s, struct def_ct *tree, int max_code, int send) {
    int prevlen = -1, nextlen = tree[0].dl.len, count = 0;
    int max_count = nextlen ? 7 : 138, min_count = nextlen ? 4 : 3;
    if (!send) tree[max_code + 1].dl.len = 0xffffu;
    for (int n = 0; n <= max_code; n++) {
        int curlen = nextlen; nextlen = tree[n + 1].dl.len;
        if (++count < max_count && curlen == nextlen) continue;
        if (!send) {
            if (count < min_count) s->bl_tree[curlen].fc.freq += (uint16_t)count;
            else if (curlen) { if (curlen != prevlen) s->bl_tree[curlen].fc.freq++; s->bl_tree[16].fc.freq++; }
            else s->bl_tree[count <= 10 ? 17 : 18].fc.freq++;
        } else if (count < min_count) {
            do def_send_bits(s, s->bl_tree[curlen].fc.code, s->bl_tree[curlen].dl.len); while (--count);
        } else if (curlen) {
            if (curlen != prevlen) { def_send_bits(s, s->bl_tree[curlen].fc.code, s->bl_tree[curlen].dl.len); count--; }
            def_send_bits(s, s->bl_tree[16].fc.code, s->bl_tree[16].dl.len); def_send_bits(s, count - 3, 2);
        } else {
            int sym = count <= 10 ? 17 : 18;
            def_send_bits(s, s->bl_tree[sym].fc.code, s->bl_tree[sym].dl.len);
            def_send_bits(s, count - (sym == 17 ? 3 : 11), sym == 17 ? 3 : 7);
        }
        count = 0; prevlen = curlen;
        max_count = !nextlen ? 138 : curlen == nextlen ? 6 : 7;
        min_count = !nextlen ? 3 : curlen == nextlen ? 3 : 4;
    }
}
static void def_compress_block(struct png_deflate *s, const struct def_ct *ltree, const struct def_ct *dtree) {
    for (unsigned sx = 0; sx < s->sym_next; sx += 3) {
        unsigned dist = s->sym_buf[sx] + ((unsigned)s->sym_buf[sx + 1] << 8);
        int lc = s->sym_buf[sx + 2];
        if (!dist) def_send_bits(s, ltree[lc].fc.code, ltree[lc].dl.len);
        else {
            unsigned code = s->length_code[lc];
            def_send_bits(s, ltree[code + DEF_LITERALS + 1].fc.code, ltree[code + DEF_LITERALS + 1].dl.len);
            if (zl_len_extra[code]) def_send_bits(s, lc - (zl_len_base[code] - 3), zl_len_extra[code]);
            dist--; code = dist < 256 ? s->dist_code[dist] : s->dist_code[256 + (dist >> 7)];
            def_send_bits(s, dtree[code].fc.code, dtree[code].dl.len);
            if (zl_dist_extra[code]) def_send_bits(s, (int)(dist - (unsigned)(zl_dist_base[code] - 1)), zl_dist_extra[code]);
        }
    }
    def_send_bits(s, ltree[DEF_END_BLOCK].fc.code, ltree[DEF_END_BLOCK].dl.len);
}
static int def_flush_pending(struct png_deflate *s) {
    if (!s->pending) return 1;
    if (s->pending > SIZE_MAX - s->out_len) return 0;
    size_t need = s->out_len + s->pending;
    if (need > s->out_cap) {
        size_t ncap = s->out_cap ? s->out_cap * 2 : 8192;
        while (ncap < need) ncap = ncap > SIZE_MAX / 2 ? need : ncap * 2;
        unsigned char *grown = realloc(s->out, ncap);
        if (!grown) return 0;
        s->out = grown; s->out_cap = ncap;
    }
    memcpy(s->out + s->out_len, s->pending_buf, s->pending);
    s->out_len += s->pending; s->pending = 0;
    return 1;
}
static int def_flush_block(struct png_deflate *s, int last) {
    const unsigned char *buf = s->block_start >= 0 ? s->window + s->block_start : NULL;
    unsigned long slen = (unsigned long)((long)s->strstart - s->block_start);
    def_build_tree(s, &s->l_desc); def_build_tree(s, &s->d_desc);
    def_walk_tree(s, s->dyn_ltree, s->l_desc.max_code, 0);
    def_walk_tree(s, s->dyn_dtree, s->d_desc.max_code, 0);
    def_build_tree(s, &s->bl_desc);
    int max_bl = DEF_BL_CODES - 1;
    while (max_bl >= 3 && !s->bl_tree[zl_bl_order[max_bl]].dl.len) max_bl--;
    s->opt_len += 3ul * (unsigned long)(max_bl + 1) + 14ul;
    unsigned long opt_b = (s->opt_len + 10ul) >> 3, stat_b = (s->static_len + 10ul) >> 3;
    if (stat_b <= opt_b) opt_b = stat_b;
    if (slen + 4ul <= opt_b && buf) {
        def_send_bits(s, last, 3); def_bi_windup(s);
        def_put_short(s, (uint16_t)slen); def_put_short(s, (uint16_t)~slen);
        for (unsigned long i = 0; i < slen; i++) def_put_byte(s, buf[i]);
    } else if (stat_b == opt_b) {
        def_send_bits(s, 2 + last, 3); def_compress_block(s, s->static_ltree, s->static_dtree);
    } else {
        def_send_bits(s, 4 + last, 3);
        def_send_bits(s, s->l_desc.max_code - 256, 5); def_send_bits(s, s->d_desc.max_code, 5); def_send_bits(s, max_bl - 3, 4);
        for (int r = 0; r <= max_bl; r++) def_send_bits(s, s->bl_tree[zl_bl_order[r]].dl.len, 3);
        def_walk_tree(s, s->dyn_ltree, s->l_desc.max_code, 1); def_walk_tree(s, s->dyn_dtree, s->d_desc.max_code, 1);
        def_compress_block(s, s->dyn_ltree, s->dyn_dtree);
    }
    def_init_block(s);
    if (last) def_bi_windup(s);
    s->block_start = (long)s->strstart;
    return def_flush_pending(s);
}
static inline int def_tally(struct png_deflate *s, unsigned dist, unsigned lc) {
    s->sym_buf[s->sym_next++] = (unsigned char)dist;
    s->sym_buf[s->sym_next++] = (unsigned char)(dist >> 8);
    s->sym_buf[s->sym_next++] = (unsigned char)lc;
    if (!dist) s->dyn_ltree[lc].fc.freq++;
    else {
        dist--;
        s->dyn_ltree[s->length_code[lc] + DEF_LITERALS + 1].fc.freq++;
        s->dyn_dtree[dist < 256 ? s->dist_code[dist] : s->dist_code[256 + (dist >> 7)]].fc.freq++;
    }
    return s->sym_next == s->sym_end;
}
static inline void def_insert_string(struct png_deflate *s, unsigned str, unsigned *match_head) {
    s->ins_h = ((s->ins_h << DEF_HASH_SHIFT) ^ s->window[str + 2]) & DEF_HASH_MASK;
    *match_head = s->prev[str & s->w_mask] = s->head[s->ins_h];
    s->head[s->ins_h] = (uint16_t)str;
}
static void def_fill_window(struct png_deflate *s) {
    unsigned wsize = s->w_size;
    do {
        unsigned more = (unsigned)(s->window_size - (size_t)s->lookahead - (size_t)s->strstart);
        if (s->strstart >= wsize + wsize - DEF_MIN_LOOKAHEAD) {
            memcpy(s->window, s->window + wsize, wsize);
            s->match_start -= wsize; s->strstart -= wsize; s->block_start -= (long)wsize;
            if (s->insert > s->strstart) s->insert = s->strstart;
            for (unsigned i = 0; i < DEF_HASH_SIZE; i++) { unsigned m = s->head[i]; s->head[i] = (uint16_t)(m >= wsize ? m - wsize : 0); }
            for (unsigned i = 0; i < wsize; i++) { unsigned m = s->prev[i]; s->prev[i] = (uint16_t)(m >= wsize ? m - wsize : 0); }
            more += wsize;
        }
        if (s->in_pos >= s->in_len) break;
        size_t avail = s->in_len - s->in_pos, n = avail < more ? avail : more;
        memcpy(s->window + s->strstart + s->lookahead, s->in + s->in_pos, n);
        s->adler = png_adler32(s->adler, s->in + s->in_pos, n);
        s->in_pos += n; s->lookahead += (unsigned)n;
        if (s->lookahead + s->insert >= DEF_MIN_MATCH) {
            unsigned str = s->strstart - s->insert;
            s->ins_h = ((s->window[str] << DEF_HASH_SHIFT) ^ s->window[str + 1]) & DEF_HASH_MASK;
            while (s->insert) {
                unsigned dummy; def_insert_string(s, str++, &dummy); s->insert--;
                if (s->lookahead + s->insert < DEF_MIN_MATCH) break;
            }
        }
    } while (s->lookahead < DEF_MIN_LOOKAHEAD && s->in_pos < s->in_len);
}
static unsigned def_longest_match(struct png_deflate *s, unsigned cur_match) {
    unsigned chain_len = 128u, wmask = s->w_mask, limit = s->strstart > s->w_size - DEF_MIN_LOOKAHEAD ? s->strstart - (s->w_size - DEF_MIN_LOOKAHEAD) : 0;
    const unsigned char *scan = s->window + s->strstart, *win = s->window;
    const uint16_t *prev = s->prev;
    int best_len = (int)s->prev_length, nice_match = 128;
    if (s->prev_length >= 8u) chain_len >>= 2;
    if ((unsigned)nice_match > s->lookahead) nice_match = (int)s->lookahead;
    unsigned char scan_end1 = scan[best_len - 1], scan_end = scan[best_len];
    do {
        const unsigned char *match = win + cur_match;
        if (match[best_len] != scan_end || match[best_len - 1] != scan_end1 || match[0] != scan[0] || match[1] != scan[1]) continue;
        int len = 2;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        while (len <= (int)DEF_MAX_MATCH - 8) {
            uint64_t a, b; memcpy(&a, scan + len, 8); memcpy(&b, match + len, 8);
            uint64_t diff = a ^ b;
            if (diff) { len += __builtin_ctzll(diff) >> 3; goto measured; }
            len += 8;
        }
#endif
        while (len < (int)DEF_MAX_MATCH && scan[len] == match[len]) len++;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    measured:
#endif
        if (len > best_len) {
            s->match_start = cur_match; best_len = len;
            if (len >= nice_match) break;
            scan_end1 = scan[best_len - 1]; scan_end = scan[best_len];
        }
    } while ((cur_match = prev[cur_match & wmask]) > limit && --chain_len);
    return (unsigned)best_len <= s->lookahead ? (unsigned)best_len : s->lookahead;
}
static int png_deflate(const unsigned char *in, size_t in_len, int window, int filtered, unsigned char **out, size_t *out_len) {
    if (window == 8) window = 9;
    struct png_deflate *s = calloc(1, sizeof(*s));
    if (!s) return 0;
    s->in = in; s->in_len = in_len; s->w_bits = (unsigned)window; s->w_size = 1u << s->w_bits; s->w_mask = s->w_size - 1u;
    s->window_size = 2u * (size_t)s->w_size; s->filtered = filtered; s->adler = 1u;
    s->match_length = s->prev_length = DEF_MIN_MATCH - 1u;
    size_t sz_win = s->window_size + 16u, sz_prev = s->w_size * sizeof(uint16_t);
    size_t sz_head = DEF_HASH_SIZE * sizeof(uint16_t), sz_pend = DEF_LIT_BUFSIZE * 8u;
    unsigned char *arena = calloc(1, sz_win + sz_prev + sz_head + sz_pend + DEF_LIT_BUFSIZE * 3u);
    int ok = 0;
    if (!arena) goto done;
    s->window = arena; s->prev = (uint16_t *)(arena + sz_win); s->head = (uint16_t *)(arena + sz_win + sz_prev);
    s->pending_buf = arena + sz_win + sz_prev + sz_head; s->sym_buf = s->pending_buf + sz_pend; s->sym_end = (DEF_LIT_BUFSIZE - 1u) * 3u;
    def_tr_init(s);
    unsigned header = ((8u + ((s->w_bits - 8u) << 4)) << 8) | (2u << 6);
    header += 31u - (header % 31u);
    def_put_short_msb(s, (uint16_t)header);
    if (!def_flush_pending(s)) goto done;
    unsigned max_dist = s->w_size - DEF_MIN_LOOKAHEAD;
    for (;;) {
        if (s->lookahead < DEF_MIN_LOOKAHEAD) { def_fill_window(s); if (!s->lookahead) break; }
        unsigned hash_head = 0;
        if (s->lookahead >= DEF_MIN_MATCH) def_insert_string(s, s->strstart, &hash_head);
        s->prev_length = s->match_length; s->prev_match = s->match_start; s->match_length = DEF_MIN_MATCH - 1u;
        if (hash_head && s->prev_length < 16u && s->strstart - hash_head <= max_dist) {
            s->match_length = def_longest_match(s, hash_head);
            if (s->match_length <= 5u && (s->filtered || (s->match_length == DEF_MIN_MATCH && s->strstart - s->match_start > DEF_TOO_FAR)))
                s->match_length = DEF_MIN_MATCH - 1u;
        }
        if (s->prev_length >= DEF_MIN_MATCH && s->match_length <= s->prev_length) {
            unsigned max_ins = s->strstart + s->lookahead - DEF_MIN_MATCH, dummy;
            int bflush = def_tally(s, s->strstart - 1u - s->prev_match, s->prev_length - DEF_MIN_MATCH);
            s->lookahead -= s->prev_length - 1u; s->prev_length -= 2u;
            do { if (++s->strstart <= max_ins) def_insert_string(s, s->strstart, &dummy); } while (--s->prev_length);
            s->match_available = 0; s->match_length = DEF_MIN_MATCH - 1u; s->strstart++;
            if (bflush && !def_flush_block(s, 0)) goto done;
        } else if (s->match_available) {
            if (def_tally(s, 0, s->window[s->strstart - 1u]) && !def_flush_block(s, 0)) goto done;
            s->strstart++; s->lookahead--;
        } else { s->match_available = 1; s->strstart++; s->lookahead--; }
    }
    if (s->match_available) { def_tally(s, 0, s->window[s->strstart - 1u]); s->match_available = 0; }
    if (!def_flush_block(s, 1)) goto done;
    def_put_short_msb(s, (uint16_t)(s->adler >> 16)); def_put_short_msb(s, (uint16_t)s->adler);
    if (!def_flush_pending(s)) goto done;
    *out = s->out; *out_len = s->out_len; ok = 1;
done:
    if (!ok) free(s->out);
    free(arena); free(s); return ok;
}

struct png_reader {
    const unsigned char *bytes, *in_next;
    size_t length, offset, in_avail;
    uint32_t width, height, palette_count, trans_count, trans_gray, trans_rgb[3];
    uint32_t chunk_length, chunk_name, crc, idat_size, next_sequence, stride;
    unsigned depth, color, interlace, mode;
    unsigned char seen[RULE_COUNT], palette[3 * MAX_PALETTE], trans[MAX_PALETTE];
    int have_trns, have_bkgd, stream_ended;
    struct png_inflate *inflate;
    enum png_output output;
    unsigned char *pixels, **rows, *work;
};

static int read_bytes(struct png_reader *p, void *out, size_t n) {
    if (n > p->length - p->offset) return 0;
    memcpy(out, p->bytes + p->offset, n); p->offset += n; return 1;
}
static int chunk_bytes(struct png_reader *p, unsigned char *out, uint32_t n) {
    if (!read_bytes(p, out, n)) return 0;
    p->crc = tomoe_png_crc32(p->crc, out, n); return 1;
}
static int read_header(struct png_reader *p) {
    unsigned char h[8];
    if (!read_bytes(p, h, 8) || (h[0] & 0x80)) return 0;
    p->chunk_length = be32(h); p->chunk_name = be32(h + 4);
    for (unsigned i = 0; i < 4; i++) {
        unsigned c = h[4 + i];
        if (c < 'A' || (c > 'Z' && c < 'a') || c > 'z' || (i == 2 && c > 'Z')) return 0;
    }
    p->crc = tomoe_png_crc32(0, h + 4, 4); return 1;
}
static int finish_chunk(struct png_reader *p, uint32_t skip, int as_ancillary) {
    unsigned char stored[4];
    if (skip > p->length - p->offset) return 1;
    if (skip) { p->crc = tomoe_png_crc32(p->crc, p->bytes + p->offset, skip); p->offset += skip; }
    if (!read_bytes(p, stored, 4)) return 1;
    return be32(stored) == p->crc ? 0 : (as_ancillary || (p->chunk_name & 0x20000000u)) ? 2 : 1;
}
static int skip_or_fail(struct png_reader *p, uint32_t skip) { return finish_chunk(p, skip, 0) == 1 ? 1 : -1; }

static int handle_ihdr(struct png_reader *p) {
    unsigned char h[13];
    if (!chunk_bytes(p, h, 13) || finish_chunk(p, 0, 0) || ((h[0] | h[4]) & 0x80)) return 1;
    uint32_t w = be32(h), ht = be32(h + 4); unsigned d = h[8], c = h[9];
    if (!w || w > DIMENSION_LIMIT || !ht || ht > DIMENSION_LIMIT || (d != 1 && d != 2 && d != 4 && d != 8 && d != 16)) return 1;
    if (c != COLOR_GRAY && c != COLOR_RGB && c != COLOR_PALETTE && c != COLOR_GRAY_ALPHA && c != COLOR_RGB_ALPHA) return 1;
    if ((c == COLOR_PALETTE && d > 8) || (c != COLOR_GRAY && c != COLOR_PALETTE && d < 8) || h[10] || h[11] || h[12] > 1) return 1;
    p->width = w; p->height = ht; p->depth = d; p->color = c; p->interlace = h[12]; p->mode |= MODE_IHDR;
    return 0;
}
static int handle_plte(struct png_reader *p) {
    unsigned char pal[3 * MAX_PALETTE]; int non_pal = p->color != COLOR_PALETTE;
    if ((p->mode & (MODE_PLTE | MODE_IDAT)) || !(p->color & COLOR_RGB) ||
            p->chunk_length > 3 * MAX_PALETTE || p->chunk_length % 3 || (non_pal && (p->have_trns || p->have_bkgd)))
        return finish_chunk(p, p->chunk_length, non_pal) == 1 ? 1 : (non_pal ? -1 : 1);
    unsigned limit = non_pal ? MAX_PALETTE : 1u << p->depth, count = p->chunk_length / 3;
    if (count > limit) count = limit;
    if (!chunk_bytes(p, pal, count * 3) || finish_chunk(p, p->chunk_length - count * 3, non_pal) == 1 || !count) return 1;
    memcpy(p->palette, pal, count * 3); p->palette_count = count; p->mode |= MODE_PLTE;
    return 0;
}
static int handle_trns(struct png_reader *p) {
    unsigned char data[MAX_PALETTE]; uint32_t len = p->chunk_length;
    if (p->color == COLOR_GRAY) {
        if (len != 2) return skip_or_fail(p, len);
        if (!chunk_bytes(p, data, 2)) return 1;
        p->trans_gray = be16(data); p->trans_count = 1;
    } else if (p->color == COLOR_RGB) {
        if (len != 6) return skip_or_fail(p, len);
        if (!chunk_bytes(p, data, 6)) return 1;
        p->trans_count = 1; for (int k = 0; k < 3; k++) p->trans_rgb[k] = be16(data + k * 2);
    } else if (p->color == COLOR_PALETTE) {
        if (!(p->mode & MODE_PLTE) || !len || len > p->palette_count || len > MAX_PALETTE) return skip_or_fail(p, len);
        if (!chunk_bytes(p, data, len)) return 1;
        p->trans_count = len;
    } else return skip_or_fail(p, len);
    int r = finish_chunk(p, 0, 0);
    if (r) { if (r != 1) p->trans_count = 0; return r == 1 ? 1 : -1; }
    if (p->color == COLOR_PALETTE) memcpy(p->trans, data, len);
    p->have_trns = 1; return 0;
}
static int next_sequence(struct png_reader *p, uint32_t len) {
    unsigned char seq[4];
    if (len < 4 || !chunk_bytes(p, seq, 4)) return 1;
    return ((seq[0] & 0x80) || be32(seq) != p->next_sequence++) ? 1 : 0;
}
static int handle_fctl(struct png_reader *p) {
    unsigned char d[22]; uint32_t len = p->chunk_length;
    if (next_sequence(p, len) || !(p->mode & MODE_IHDR)) return 1;
    if ((p->mode & (MODE_IDAT | MODE_FCTL)) || len != 26) return finish_chunk(p, len - 4, 0) == 1;
    if (!chunk_bytes(p, d, 22) || finish_chunk(p, 0, 0) == 1 || ((d[0] | d[4] | d[8] | d[12]) & 0x80)) return 1;
    if (be32(d + 8) || be32(d + 12) || be32(d) != p->width || be32(d + 4) != p->height) return 0;
    if (d[20] > 2 || d[21] > 1) return 1;
    p->mode |= MODE_FCTL; return 0;
}
static int handle_chunk(struct png_reader *p) {
    const struct png_rule *rule = NULL;
    for (size_t i = 0; i < RULE_COUNT; i++) if (rules[i].name == p->chunk_name) { rule = &rules[i]; break; }
    uint32_t len = p->chunk_length; int anc = (p->chunk_name & 0x20000000u) != 0;
    if (!rule) return anc ? finish_chunk(p, len, 0) == 1 : 1;
    size_t idx = (size_t)(rule - rules);
    if (rule->kind != KIND_IHDR && !(p->mode & MODE_IHDR)) return 1;
    if ((p->mode & rule->before) || (p->mode & rule->after) != rule->after ||
            (!rule->multiple && p->seen[idx]) || len < rule->shortest || len > rule->longest)
        return anc ? finish_chunk(p, len, 0) == 1 : 1;
    int r = 0;
    if (rule->kind == KIND_IHDR) r = handle_ihdr(p);
    else if (rule->kind == KIND_PLTE) r = handle_plte(p);
    else if (rule->kind == KIND_TRNS) r = handle_trns(p);
    else if (rule->kind == KIND_IEND) { if (finish_chunk(p, len, 1) == 1) return 1; p->mode |= MODE_AFTER_IDAT | MODE_IEND; return 0; }
    else if (rule->kind == KIND_BKGD) {
        unsigned char buf[6]; unsigned want = p->color == COLOR_PALETTE ? 1u : (p->color & COLOR_RGB) ? 6u : 2u;
        if ((p->color == COLOR_PALETTE && !(p->mode & MODE_PLTE)) || len != want) r = skip_or_fail(p, len);
        else if (!chunk_bytes(p, buf, len)) r = 1;
        else { int fr = finish_chunk(p, 0, 0); if (fr) r = fr == 1 ? 1 : -1; else p->have_bkgd = 1; }
    } else if (rule->kind == KIND_ACTL) {
        unsigned char d[8];
        if (!chunk_bytes(p, d, 8)) r = 1;
        else { int fr = finish_chunk(p, 0, 0); if (fr) r = fr == 1 ? 1 : -1; else if (!((d[0] | d[4]) & 0x80) && be32(d)) p->mode |= MODE_ACTL; else r = -1; }
    } else r = finish_chunk(p, len, 0) == 0 ? 0 : -1;
    if (r == 1) return 1;
    if (r == 0) p->seen[idx] = 1;
    return 0;
}
static int read_info(struct png_reader *p) {
    static const unsigned char sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
    unsigned char magic[8];
    if (!read_bytes(p, magic, 8) || memcmp(magic, sig, 8)) return 1;
    for (;;) {
        if (!read_header(p)) return 1;
        if (p->chunk_name == CHUNK('I','D','A','T')) {
            if (!(p->mode & MODE_IHDR) || (p->color == COLOR_PALETTE && !(p->mode & MODE_PLTE))) return 1;
            p->idat_size = p->chunk_length; p->mode |= MODE_IDAT; return 0;
        }
        if (p->chunk_name == CHUNK('f','c','T','L') && (p->mode & MODE_ACTL)) { if (handle_fctl(p)) return 1; continue; }
        if (p->chunk_name == CHUNK('f','d','A','T')) {
            if (!(p->mode & MODE_ACTL) || !(p->mode & MODE_FCTL) || next_sequence(p, p->chunk_length) ||
                    finish_chunk(p, p->chunk_length - 4, 0) == 1) return 1;
            continue;
        }
        if (handle_chunk(p) || (p->mode & MODE_IEND)) return 1;
    }
}
static inline int source_alpha(const struct png_reader *p) { return (p->color & COLOR_GRAY_ALPHA) != 0 || p->have_trns; }
static inline unsigned color_channels(unsigned c) { return c == COLOR_RGB ? 3 : c == COLOR_GRAY_ALPHA ? 2 : c == COLOR_RGB_ALPHA ? 4 : 1; }
static const uint8_t adam7_x0[7] = {0,4,0,2,0,1,0}, adam7_y0[7] = {0,0,4,0,2,0,1}, adam7_xs[7] = {8,8,4,4,2,2,1}, adam7_ys[7] = {8,8,8,4,4,2,2};
static void pass_extent(const struct png_reader *p, unsigned pass, uint32_t *w, uint32_t *h) {
    if (!p->interlace) { *w = p->width; *h = p->height; return; }
    *w = p->width > adam7_x0[pass] ? (p->width - adam7_x0[pass] + adam7_xs[pass] - 1) / adam7_xs[pass] : 0;
    *h = p->height > adam7_y0[pass] ? (p->height - adam7_y0[pass] + adam7_ys[pass] - 1) / adam7_ys[pass] : 0;
}
static inline unsigned paeth(unsigned a, unsigned b, unsigned c) {
    int p = (int)a + (int)b - (int)c, pa = p - (int)a, pb = p - (int)b, pc = p - (int)c;
    pa = pa < 0 ? -pa : pa; pb = pb < 0 ? -pb : pb; pc = pc < 0 ? -pc : pc;
    return (pa <= pb && pa <= pc) ? a : pb <= pc ? b : c;
}
static inline void put8(unsigned char *row, uint32_t x, unsigned r, unsigned g, unsigned b, unsigned a, enum png_output out) {
    if (out == OUT_RGBA8) {
        unsigned char *px = row + (size_t)x * 4; px[0] = (unsigned char)r; px[1] = (unsigned char)g; px[2] = (unsigned char)b; px[3] = (unsigned char)a;
    } else {
        uint32_t px = out == OUT_RGB24 ? (UINT32_C(0xff000000) | r << 16 | g << 8 | b) : 0;
        if (out != OUT_RGB24 && a) {
            if (a != 0xff) { r = (r * a + 127u) / 255u; g = (g * a + 127u) / 255u; b = (b * a + 127u) / 255u; }
            px = a << 24 | r << 16 | g << 8 | b;
        }
        memcpy(row + (size_t)x * 4, &px, 4);
    }
}
static void paint_row(struct png_reader *p, const unsigned char *src, uint32_t y, unsigned pass, uint32_t pw) {
    unsigned char *dst = p->output == OUT_RGBA8 ? p->rows[y] : p->pixels + (size_t)y * p->stride;
    unsigned depth = p->depth, color = p->color, ch = color_channels(color);
    int alpha = source_alpha(p), eight = p->output != OUT_RGBA128F && p->output != OUT_RGB96F;
    if (!p->interlace && depth == 8 && (color == COLOR_RGB_ALPHA || color == COLOR_RGB) && !p->have_trns && eight) {
        if (p->output == OUT_RGBA8 && color == COLOR_RGB_ALPHA) { memcpy(dst, src, (size_t)pw * 4); return; }
        for (uint32_t i = 0; i < pw; i++, src += ch) put8(dst, i, src[0], src[1], src[2], ch == 4 ? src[3] : 255u, p->output);
        return;
    }
    for (uint32_t i = 0; i < pw; i++) {
        uint32_t x = p->interlace ? adam7_x0[pass] + i * adam7_xs[pass] : i;
        unsigned r = 0, g = 0, b = 0, a = depth == 16 ? 65535u : 255u;
        if (color == COLOR_PALETTE) {
            unsigned idx = depth == 8 ? src[i] : (src[(i * depth) >> 3] >> (8 - depth - ((i * depth) & 7))) & ((1u << depth) - 1u);
            if (idx < p->palette_count) { r = p->palette[idx * 3]; g = p->palette[idx * 3 + 1]; b = p->palette[idx * 3 + 2]; }
            if (p->have_trns && idx < p->trans_count) a = p->trans[idx];
        } else if (depth < 8) {
            unsigned mul = depth == 1 ? 255u : depth == 2 ? 85u : 17u, mask = (1u << depth) - 1u;
            r = g = b = ((src[(i * depth) >> 3] >> (8 - depth - ((i * depth) & 7))) & mask) * mul;
            if (p->have_trns && r == (p->trans_gray & mask) * mul) a = 0;
        } else {
            unsigned sb = depth >> 3; const unsigned char *px = src + (size_t)i * ch * sb;
            unsigned s0 = sb == 1 ? px[0] : be16(px), s1 = ch >= 2 ? (sb == 1 ? px[1] : be16(px + 2)) : 0;
            if (ch <= 2) {
                r = g = b = s0;
                if (ch == 2) a = s1; else if (p->have_trns && r == (sb == 1 ? (p->trans_gray & 0xff) : p->trans_gray)) a = 0;
            } else {
                unsigned s2 = sb == 1 ? px[2] : be16(px + 4); r = s0; g = s1; b = s2;
                if (ch == 4) a = sb == 1 ? px[3] : be16(px + 6);
                else if (p->have_trns && r == (sb == 1 ? (p->trans_rgb[0] & 0xff) : p->trans_rgb[0]) &&
                         g == (sb == 1 ? (p->trans_rgb[1] & 0xff) : p->trans_rgb[1]) &&
                         b == (sb == 1 ? (p->trans_rgb[2] & 0xff) : p->trans_rgb[2])) a = 0;
            }
        }
        if (eight) {
            if (depth == 16) { r >>= 8; g >>= 8; b >>= 8; a = alpha ? a >> 8 : 255u; }
            put8(dst, x, r, g, b, a, p->output);
        } else {
            float *fp = (float *)dst + (size_t)x * (p->output == OUT_RGB96F ? 3 : 4);
            float af = p->output == OUT_RGB96F ? 1.f : (float)a / 65535.f;
            fp[0] = (float)r / 65535.f * af; fp[1] = (float)g / 65535.f * af; fp[2] = (float)b / 65535.f * af;
            if (p->output != OUT_RGB96F) fp[3] = af;
        }
    }
}
static int idat_refill(struct png_reader *p) {
    while (!p->idat_size) {
        if (finish_chunk(p, 0, 0) || !read_header(p) || p->chunk_name != CHUNK('I','D','A','T')) return 1;
        p->idat_size = p->chunk_length;
    }
    uint32_t avail = p->idat_size;
    if (avail > p->length - p->offset) return 1;
    p->in_next = p->bytes + p->offset; p->in_avail = avail;
    p->crc = tomoe_png_crc32(p->crc, p->in_next, avail); p->offset += avail; p->idat_size = 0;
    return 0;
}
static int read_idat(struct png_reader *p, unsigned char *out, size_t count) {
    while (count) {
        if (!p->in_avail && !p->inflate->bitcnt && idat_refill(p)) return 1;
        size_t bin = p->in_avail, bout = count;
        int res = png_inflate_step(p->inflate, &p->in_next, &p->in_avail, &out, &count);
        if (res == INF_RES_END) { p->mode |= MODE_AFTER_IDAT; p->stream_ended = 1; return count != 0; }
        if (res != INF_RES_OK) return 1;
        if (count && !p->in_avail && !bin && bout == count && idat_refill(p)) return 1;
    }
    return 0;
}
static int finish_idat(struct png_reader *p) {
    if (!p->stream_ended) {
        unsigned char buf[1024]; size_t total = 0;
        for (;;) {
            if (!p->in_avail && !p->inflate->bitcnt && idat_refill(p)) return 1;
            unsigned char *out = buf; size_t out_avail = sizeof(buf), bin = p->in_avail;
            int res = png_inflate_step(p->inflate, &p->in_next, &p->in_avail, &out, &out_avail);
            if (res == INF_RES_END) { p->mode |= MODE_AFTER_IDAT; p->stream_ended = 1; break; }
            total += (size_t)(out - buf);
            if (res != INF_RES_OK) break;
            if (!p->in_avail && !bin && out == buf) { if (idat_refill(p)) return 1; continue; }
            if (!total) break;
        }
        p->mode |= MODE_AFTER_IDAT; p->stream_ended = 1;
    }
    if (p->inflate) { p->in_next = NULL; p->in_avail = 0; free(p->inflate); p->inflate = NULL; if (finish_chunk(p, p->idat_size, 0)) return 1; }
    return 0;
}
static int unfilter_row(const unsigned char *row, unsigned char *out, const unsigned char *prev, size_t n, unsigned bpp) {
    unsigned f = row[0]; const unsigned char *src = row + 1; size_t head = bpp < n ? bpp : n;
    if (f > 4) return 1;
    if (f == 0) memcpy(out, src, n);
    else if (f == 1) { memcpy(out, src, head); for (size_t i = head; i < n; i++) out[i] = (unsigned char)(src[i] + out[i - bpp]); }
    else if (f == 2) { for (size_t i = 0; i < n; i++) out[i] = (unsigned char)(src[i] + prev[i]); }
    else if (f == 3) {
        for (size_t i = 0; i < head; i++) out[i] = (unsigned char)(src[i] + (prev[i] >> 1));
        for (size_t i = head; i < n; i++) out[i] = (unsigned char)(src[i] + ((out[i - bpp] + prev[i]) >> 1));
    } else {
        for (size_t i = 0; i < head; i++) out[i] = (unsigned char)(src[i] + prev[i]);
        for (size_t i = head; i < n; i++) out[i] = (unsigned char)(src[i] + paeth(out[i - bpp], prev[i], prev[i - bpp]));
    }
    return 0;
}
static enum png_status decode(struct png_reader *p) {
    if (read_info(p)) return PNG_BAD;
    if (p->output != OUT_RGBA8) {
        if (p->width > 32767 || p->height > 32767) return PNG_BAD;
        int alpha = source_alpha(p);
        p->output = !alpha ? (p->depth == 16 ? OUT_RGB96F : OUT_RGB24) : (p->depth == 16 ? OUT_RGBA128F : OUT_ARGB32);
        p->stride = p->width * (p->output == OUT_RGB96F ? 12u : p->output == OUT_RGBA128F ? 16u : 4u);
        if (!p->stride) return PNG_BAD;
        if (!(p->pixels = malloc((size_t)p->stride * p->height))) return PNG_HARD;
    }
    unsigned pbits = color_channels(p->color) * p->depth, bpp = (pbits + 7) / 8;
    size_t largest = 0;
    for (unsigned pass = 0; pass < 7; pass++) {
        uint32_t w, h; pass_extent(p, pass, &w, &h);
        if (w && h) { size_t rb = ((size_t)w * pbits + 7) / 8; if (rb > largest) largest = rb; }
    }
    if (!largest) return PNG_BAD;
    size_t slot = largest + 1;
    p->work = malloc(slot * 3); p->inflate = calloc(1, sizeof(*p->inflate));
    if (!p->work || !p->inflate) return PNG_HARD;
    p->inflate->state = INF_HEAD; p->inflate->adler = 1;
    unsigned char *row = p->work, *prev = p->work + slot, *line = p->work + slot * 2;
    for (unsigned pass = p->interlace ? 0 : 6; pass < 7; pass++) {
        uint32_t w, h; pass_extent(p, pass, &w, &h);
        if (!w || !h) continue;
        size_t rb = ((size_t)w * pbits + 7) / 8;
        memset(prev, 0, rb + 1);
        for (uint32_t y = 0; y < h; y++) {
            if (read_idat(p, row, rb + 1) || unfilter_row(row, line, prev, rb, bpp)) return PNG_BAD;
            paint_row(p, line, p->interlace ? adam7_y0[pass] + y * adam7_ys[pass] : y, pass, w);
            unsigned char *tmp = prev; prev = line; line = tmp;
        }
    }
    if (finish_idat(p)) return PNG_BAD;
    for (;;) {
        if (!read_header(p)) return PNG_BAD;
        if (p->chunk_name == CHUNK('I','D','A','T')) { if (finish_chunk(p, p->chunk_length, 0)) return PNG_BAD; continue; }
        p->mode |= MODE_AFTER_IDAT;
        if (handle_chunk(p)) return PNG_BAD;
        if (p->mode & MODE_IEND) return PNG_OK;
    }
}
enum png_status tomoe_png_decode(const unsigned char *bytes, size_t length, struct png_image *image) {
    struct png_reader r = { .bytes = bytes, .length = length, .output = OUT_ARGB32 };
    enum png_status st = decode(&r); free(r.inflate); free(r.work);
    if (st != PNG_OK) { free(r.pixels); return st; }
    image->width = r.width; image->height = r.height; image->stride = r.stride; image->pixels = r.pixels;
    image->format = r.output == OUT_RGB24 ? PNG_FORMAT_RGB24 : r.output == OUT_RGB96F ? PNG_FORMAT_RGB96F :
        r.output == OUT_RGBA128F ? PNG_FORMAT_RGBA128F : PNG_FORMAT_ARGB32;
    return PNG_OK;
}
enum png_status tomoe_png_geometry(const unsigned char *bytes, size_t length, struct png_geometry *geometry) {
    struct png_reader r = { .bytes = bytes, .length = length };
    if (read_info(&r)) return PNG_BAD;
    *geometry = (struct png_geometry){ r.width, r.height, source_alpha(&r) };
    return PNG_OK;
}
enum png_status tomoe_png_rgba8(const unsigned char *bytes, size_t length, unsigned char *const *rows, size_t rowbytes) {
    struct png_reader r = { .bytes = bytes, .length = length, .output = OUT_RGBA8, .rows = (unsigned char **)rows, .stride = (uint32_t)rowbytes };
    enum png_status st = decode(&r); free(r.inflate); free(r.work); return st;
}

static inline size_t abs_byte(unsigned char v) { return v < 128 ? v : 256u - v; }

static size_t filter_bytes(unsigned f, const unsigned char *row, const unsigned char *prev,
        unsigned char *out, size_t n, unsigned bpp, size_t limit) {
    size_t sum = 0, head = bpp < n ? bpp : n;
    if (f == 0) { memcpy(out, row, n); for (size_t i = 0; i < n; i++) sum += abs_byte(row[i]); return sum; }
    if (f == 2) {
        for (size_t i = 0; i < n; i++) { out[i] = (unsigned char)(row[i] - prev[i]); sum += abs_byte(out[i]); if (sum >= limit) return limit; }
        return sum;
    }
    for (size_t i = 0; i < head; i++) {
        unsigned p = f == 1 ? 0u : f == 3 ? (prev[i] >> 1) : prev[i];
        out[i] = (unsigned char)(row[i] - p); sum += abs_byte(out[i]);
    }
    if (sum >= limit) return limit;
    if (f == 1) {
        for (size_t i = head; i < n; i++) { out[i] = (unsigned char)(row[i] - row[i - bpp]); sum += abs_byte(out[i]); if (sum >= limit) return limit; }
    } else if (f == 3) {
        for (size_t i = head; i < n; i++) { out[i] = (unsigned char)(row[i] - ((row[i - bpp] + prev[i]) >> 1)); sum += abs_byte(out[i]); if (sum >= limit) return limit; }
    } else {
        for (size_t i = head; i < n; i++) { out[i] = (unsigned char)(row[i] - paeth(row[i - bpp], prev[i], prev[i - bpp])); sum += abs_byte(out[i]); if (sum >= limit) return limit; }
    }
    return sum;
}
static int append_buf(unsigned char **buf, size_t *len, size_t *cap, const void *data, size_t n) {
    if (*len + n > *cap) {
        size_t ncap = *cap ? *cap : 4096;
        while (ncap < *len + n) { if (ncap > SIZE_MAX / 2) return 0; ncap *= 2; }
        unsigned char *grown = realloc(*buf, ncap);
        if (!grown) return 0;
        *buf = grown; *cap = ncap;
    }
    if (n) memcpy(*buf + *len, data, n);
    *len += n; return 1;
}
static int append_chunk(unsigned char **buf, size_t *len, size_t *cap, const char name[4], const unsigned char *data, size_t n) {
    unsigned char hdr[8], trl[4];
    put32(hdr, (uint32_t)n); memcpy(hdr + 4, name, 4);
    put32(trl, tomoe_png_crc32(tomoe_png_crc32(0, hdr + 4, 4), data, n));
    return append_buf(buf, len, cap, hdr, 8) && append_buf(buf, len, cap, data, n) && append_buf(buf, len, cap, trl, 4);
}
enum png_status tomoe_png_encode(const unsigned char *argb32, uint32_t width, uint32_t height,
        size_t stride, unsigned char **data, size_t *length) {
    static const unsigned char sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 }, bkgd[6] = { 0, 255, 0, 255, 0, 255 };
    if (!width || !height) return PNG_BAD;
    unsigned alpha = 0;
    for (uint32_t y = 0; y < height && !alpha; y++) {
        const unsigned char *row = argb32 + (size_t)y * stride;
        for (uint32_t x = 0; x < width; x++) if (row[(size_t)x * 4 + 3] != 0xff) { alpha = 1; break; }
    }
    unsigned bpp = alpha ? 4u : 3u, filters = 0xf8u;
    size_t rowbytes = (size_t)width * bpp, total = (rowbytes + 1) * height;
    if (height == 1) filters &= ~(0x20u | 0x40u | 0x80u);
    if (width == 1) filters &= ~(0x10u | 0x40u | 0x80u);
    if (!filters) filters = 0x08u;
    unsigned char *filtered = malloc(total), *work = calloc(1, rowbytes * 3), *compressed = NULL, *file = NULL;
    size_t cap = 0, file_len = 0, comp_len = 0;
    enum png_status st = PNG_HARD;
    if (!filtered || !work) goto done;
    unsigned char *raw = work, *prev = work + rowbytes, *trial = work + rowbytes * 2;
    for (uint32_t y = 0; y < height; y++) {
        const unsigned char *src = argb32 + (size_t)y * stride;
        unsigned char *dst = filtered + (size_t)y * (rowbytes + 1);
        for (uint32_t x = 0; x < width; x++) {
            uint32_t px; memcpy(&px, src + (size_t)x * 4, 4);
            unsigned char *o = raw + (size_t)x * bpp;
            unsigned r = (px >> 16) & 0xff, g = (px >> 8) & 0xff, b = px & 0xff, a = px >> 24;
            if (!alpha) { o[0] = (unsigned char)r; o[1] = (unsigned char)g; o[2] = (unsigned char)b; }
            else if (!a) { o[0] = o[1] = o[2] = o[3] = 0; }
            else if (a == 255) { o[0] = (unsigned char)r; o[1] = (unsigned char)g; o[2] = (unsigned char)b; o[3] = 255; }
            else { o[0] = (unsigned char)((r * 255 + a / 2) / a); o[1] = (unsigned char)((g * 255 + a / 2) / a); o[2] = (unsigned char)((b * 255 + a / 2) / a); o[3] = (unsigned char)a; }
        }
        unsigned best = 0; size_t limit = filter_bytes(0, raw, prev, dst + 1, rowbytes, bpp, SIZE_MAX);
        for (unsigned f = 1; f <= 4; f++) {
            if (!(filters & (0x08u << f))) continue;
            size_t sum = filter_bytes(f, raw, prev, trial, rowbytes, bpp, limit);
            if (sum < limit) { limit = sum; best = f; memcpy(dst + 1, trial, rowbytes); }
        }
        dst[0] = (unsigned char)best;
        unsigned char *tmp = prev; prev = raw; raw = tmp;
    }
    size_t uncomp = (rowbytes < 32768 && height < 32768) ? (rowbytes + 1) * height : 0xffffffffu;
    int window = 15;
    if (uncomp <= 16384) { unsigned half = 1u << (window - 1); while (uncomp + 262 <= half) { half >>= 1; window--; } }
    if (!png_deflate(filtered, total, window, filters != 0x08u, &compressed, &comp_len)) goto done;
    if (uncomp <= 16384 && (compressed[0] & 0x0f) == 8 && (compressed[0] & 0xf0) <= 0x70) {
        unsigned cinfo = compressed[0] >> 4, half = 1u << (cinfo + 7);
        if (uncomp <= half) {
            do { half >>= 1; --cinfo; } while (cinfo > 0 && uncomp <= half);
            unsigned cmf = (compressed[0] & 0x0fu) | (cinfo << 4), flg = compressed[1] & 0xe0u;
            compressed[0] = (unsigned char)cmf; compressed[1] = (unsigned char)(flg + 0x1fu - ((cmf << 8) + flg) % 0x1fu);
        }
    }
    unsigned char hdr[13] = {0};
    put32(hdr, width); put32(hdr + 4, height); hdr[8] = 8; hdr[9] = alpha ? COLOR_RGB_ALPHA : COLOR_RGB;
    if (!append_buf(&file, &file_len, &cap, sig, 8) || !append_chunk(&file, &file_len, &cap, "IHDR", hdr, 13) ||
            !append_chunk(&file, &file_len, &cap, "bKGD", bkgd, 6)) goto done;
    for (size_t off = 0; off < comp_len; off += IDAT_CHUNK)
        if (!append_chunk(&file, &file_len, &cap, "IDAT", compressed + off, comp_len - off > IDAT_CHUNK ? IDAT_CHUNK : comp_len - off)) goto done;
    if (!append_chunk(&file, &file_len, &cap, "IEND", hdr, 0)) goto done;
    *data = file; *length = file_len; file = NULL; st = PNG_OK;
done:
    free(filtered); free(work); free(compressed); free(file); return st;
}
int tomoe_png_glyph_info(const unsigned char *bytes, unsigned long length, unsigned long *width, unsigned long *height, int *alpha) {
    struct png_geometry g;
    if (tomoe_png_geometry(bytes, length, &g) != PNG_OK) return 1;
    *width = g.width; *height = g.height; *alpha = g.alpha; return 0;
}
int tomoe_png_glyph_rows(const unsigned char *bytes, unsigned long length, unsigned char *const *rows, unsigned long rowbytes) {
    return tomoe_png_rgba8(bytes, length, rows, rowbytes) != PNG_OK;
}
